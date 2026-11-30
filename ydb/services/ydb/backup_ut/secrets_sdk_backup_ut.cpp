#include "backup_test_base.h"

#include <ydb/core/audit/audit_config/audit_config.h>
#include <ydb/core/wrappers/ut_helpers/s3_mock.h>
#include <ydb/library/testlib/helpers.h>

#include <util/folder/tempdir.h>
#include <util/stream/file.h>

#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace NYdb;

constexpr TStringBuf SECRET_VALUE = "sdk-backup-control-value";
constexpr char SOURCE[] = "/Root/source";
constexpr char RESTORED[] = "/Root/restored";
constexpr char BACKUP[] = "backup";

NKikimrConfig::TAppConfig MakeSdkBackupConfig() {
    NKikimrConfig::TAppConfig config;
    auto& flags = *config.MutableFeatureFlags();
    flags.SetEnableSchemaSecrets(true);
    flags.SetEnableSecretsExport(true);
    flags.SetEnableSecretsImport(true);
    flags.SetEnablePermissionsExport(true);
    flags.SetEnableFsBackups(true);
    flags.SetEnableExportFiltering(true);

    using TAuditClass = NKikimrConfig::TAuditConfig::TLogClassConfig;
    auto& auditClass = *config.MutableAuditConfig()->AddLogClassConfig();
    auditClass.SetLogClass(TAuditClass::ExportImport);
    auditClass.SetEnableLogging(true);
    auditClass.AddLogPhase(TAuditClass::Completed);
    return config;
}

void SetAuditBackend(const std::shared_ptr<std::vector<std::string>>& lines, NKikimr::Tests::TServerSettings& settings) {
    settings.SetAuditLogBackendLines(lines);
}

// Start the server and prepare backup storage for a single test.
template <bool IsFs>
class TSdkSecretBackup {
    using TS3Mock = NKikimr::NWrappers::NTestHelpers::TS3Mock;

public:
    using TExportSettings = std::conditional_t<IsFs, NExport::TExportToFsSettings, NExport::TExportToS3Settings>;
    using TImportSettings = std::conditional_t<IsFs, NImport::TImportFromFsSettings, NImport::TImportFromS3Settings>;

    explicit TSdkSecretBackup(NKikimrConfig::TAppConfig config)
        : AuditLines(std::make_shared<std::vector<std::string>>())
        , Server(std::move(config), {}, {}, false, nullptr, std::bind_front(SetAuditBackend, AuditLines))
        , Driver(TDriverConfig().SetEndpoint(TStringBuilder() << "localhost:" << Server.GetPort())
            .SetDatabase("/Root").SetAuthToken("root@builtin"))
        , Exports(Driver)
        , Imports(Driver)
        , Operations(Driver)
        , Scheme(Driver)
        , Query(Driver)
    {
        Server.GetRuntime()->GetAppData().DataShardExportFactory = &ExportFactory;
        if constexpr (!IsFs) {
            S3Port = Server.GetPortManager().GetPort();
            S3.ConstructInPlace(TS3Mock::TSettings(S3Port));
            UNIT_ASSERT(S3->Start());
        }
    }

    ~TSdkSecretBackup() {
        Driver.Stop(true);
    }

    void CreateSourceDirectory() {
        const auto result = Scheme.MakeDirectory(SOURCE).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    }

    void CreateSourceSecret() {
        ExecuteSchemeQuery(TStringBuilder()
            << "CREATE SECRET `/Root/source/secret` WITH (value = '" << SECRET_VALUE << "');");
    }

    void CreateSourceTable() {
        ExecuteSchemeQuery("CREATE TABLE `/Root/source/table` (key Uint64, PRIMARY KEY (key));");
    }

    TExportSettings ExportSettings(const TString& prefix, const TString& source) {
        TExportSettings settings;
        settings.SourcePath(source);
        if constexpr (IsFs) {
            const auto path = TFsPath(Files.Path()) / prefix;
            path.MkDirs();
            settings.BasePath(path.GetPath());
        } else {
            SetS3Settings(settings);
            settings.DestinationPrefix(prefix);
        }
        return settings;
    }

    TImportSettings ImportSettings(const TString& prefix, const TString& destination) {
        TImportSettings settings;
        settings.DestinationPath(destination);
        if constexpr (IsFs) {
            settings.BasePath((TFsPath(Files.Path()) / prefix).GetPath());
        } else {
            SetS3Settings(settings);
            settings.SourcePrefix(prefix);
        }
        return settings;
    }

    void Export(const TExportSettings& settings) {
        if constexpr (IsFs) {
            WaitForStatus(Exports.ExportToFs(settings).GetValueSync(), EStatus::SUCCESS);
        } else {
            WaitForStatus(Exports.ExportToS3(settings).GetValueSync(), EStatus::SUCCESS);
        }
    }

    auto Import(const TImportSettings& settings) {
        if constexpr (IsFs) {
            return Imports.ImportFromFs(settings).GetValueSync();
        } else {
            return Imports.ImportFromS3(settings).GetValueSync();
        }
    }

    void Restore(const TImportSettings& settings, const EStatus expectedStatus) {
        WaitForStatus(Import(settings), expectedStatus);
    }

    void CheckRestoredObjects(const bool expectSecret) {
        // The table verifies that filtering out secrets still restores ordinary objects.
        UNIT_ASSERT(Scheme.DescribePath(TString(RESTORED) + "/table").GetValueSync().IsSuccess());
        CheckRestoredSecret(expectSecret);
    }

    void CheckRestoredSecret(const bool expectSecret) {
        UNIT_ASSERT_VALUES_EQUAL(Scheme.DescribePath(TString(RESTORED) + "/secret").GetValueSync().IsSuccess(), expectSecret);
    }

    void CheckSecretFile(const TString& prefix, const bool expectSecret) {
        const auto secret = ReadSecret(prefix);
        UNIT_ASSERT_VALUES_EQUAL(secret.Defined(), expectSecret);
        if (secret) {
            UNIT_ASSERT_STRING_CONTAINS(*secret, SECRET_VALUE);
        }
    }

    void CheckRestoredSecretValue() {
        // Compare the secret file from an export of the restored directory with the original.
        const TString restoredBackup = "restored_backup";
        Export(ExportSettings(restoredBackup, RESTORED));
        const auto original = ReadSecret(BACKUP);
        UNIT_ASSERT(original.Defined());
        UNIT_ASSERT_VALUES_EQUAL(ReadSecret(restoredBackup), original);
    }

    auto& FeatureFlags() {
        return Server.GetRuntime()->GetAppData().FeatureFlags;
    }

    void InsertSourceRows() {
        const auto result = Query.ExecuteQuery("UPSERT INTO `/Root/source/table` (key) VALUES (1), (2)",
            NQuery::TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    }

    void CheckParquetFiles() const requires (!IsFs) {
        const TString prefix = TStringBuilder() << "/test_bucket/" << BACKUP << "/";
        bool foundData = false;
        for (const auto& [key, content] : S3->GetData()) {
            if (key.StartsWith(prefix) && key.EndsWith(".parquet")) {
                UNIT_ASSERT_C(content.StartsWith("PAR1"), "Invalid Parquet header in " << key);
                foundData = true;
            }
        }
        UNIT_ASSERT_C(foundData, "Expected a Parquet data file under " << prefix);
    }

    void CheckRestoredRows() {
        const auto result = Query.ExecuteQuery("SELECT key FROM `/Root/restored/table` ORDER BY key",
            NQuery::TTxControl::BeginTx().CommitTx()).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
        TResultSetParser rows(result.GetResultSet(0));
        UNIT_ASSERT(rows.TryNextRow());
        UNIT_ASSERT_VALUES_EQUAL(rows.ColumnParser("key").GetOptionalUint64().value(), 1);
        UNIT_ASSERT(rows.TryNextRow());
        UNIT_ASSERT_VALUES_EQUAL(rows.ColumnParser("key").GetOptionalUint64().value(), 2);
        UNIT_ASSERT(!rows.TryNextRow());
    }

private:
    template <typename TSettings>
    void SetS3Settings(TSettings& settings) {
        settings.Endpoint(TStringBuilder() << "localhost:" << S3Port)
            .Scheme(ES3Scheme::HTTP)
            .Bucket("test_bucket")
            .AccessKey("key")
            .SecretKey("secret")
            .UseVirtualAddressing(false);
    }

    void ExecuteSchemeQuery(const TString& query) {
        const auto result = Query.ExecuteQuery(query, NQuery::TTxControl::NoTx()).GetValueSync();
        UNIT_ASSERT_C(result.IsSuccess(), result.GetIssues().ToString());
    }

    template <typename TOperation>
    void WaitForStatus(TOperation operation, const EStatus expectedStatus) {
        const auto deadline = TInstant::Now() + TBackupTestBaseFixture::DEFAULT_OPERATION_WAIT_TIME;
        while (!operation.Ready() && TInstant::Now() < deadline) {
            Sleep(TBackupTestBaseFixture::START_OPERATION_WAIT_TIME);
            operation = Operations.Get<TOperation>(operation.Id()).GetValueSync();
        }
        UNIT_ASSERT(operation.Ready());
        UNIT_ASSERT_VALUES_EQUAL_C(operation.Status().GetStatus(), expectedStatus, operation.Status().GetIssues().ToString());
    }

    TMaybe<TString> ReadSecret(const TString& prefix) const {
        if constexpr (IsFs) {
            const auto path = TFsPath(Files.Path()) / prefix / "secret" / "secret.pb";
            return path.Exists() ? TMaybe<TString>(TFileInput(path).ReadAll()) : Nothing();
        } else {
            const auto& data = S3->GetData();
            const auto it = data.find(TStringBuilder() << "/test_bucket/" << prefix << "/secret/secret.pb");
            return it != data.end() ? TMaybe<TString>(it->second) : Nothing();
        }
    }

private:
    const std::shared_ptr<std::vector<std::string>> AuditLines;
    NKikimr::TDataShardExportFactory ExportFactory;
    TKikimrWithGrpcAndRootSchema Server;
    TTempDir Files;
    ui16 S3Port = 0;
    TMaybe<TS3Mock> S3;
    TDriver Driver;
    NExport::TExportClient Exports;
    NImport::TImportClient Imports;
    NOperation::TOperationClient Operations;
    NYdb::NScheme::TSchemeClient Scheme;
    NQuery::TQueryClient Query;
};

} // namespace

// Check schema secret backup and restore through the public SDK over S3 and FS.
Y_UNIT_TEST_SUITE(SchemaSecretsSdkBackup) {
    Y_UNIT_TEST(RestoresParquetRowsAndSecrets) {
        auto config = MakeSdkBackupConfig();
        auto& flags = *config.MutableFeatureFlags();
        flags.SetEnableExportInParquet(true);
        flags.SetEnableImportInParquet(true);
        TSdkSecretBackup</* IsFs */ false> backup(std::move(config));
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();
        backup.InsertSourceRows();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE).Format(NExport::TParquetFormat().RowGroupSize(1)));
        backup.CheckParquetFiles();
        backup.CheckSecretFile(BACKUP, /* expectSecret */ true);

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ true);
        backup.CheckRestoredRows();
        backup.CheckRestoredSecretValue();
    }

    Y_UNIT_TEST_TWIN(IncludesSecretsByDefault, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));
        backup.CheckSecretFile(BACKUP, /* expectSecret */ true);

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ true);
        backup.CheckRestoredSecretValue();
    }

    Y_UNIT_TEST_TWIN(ExcludesSecretsAtImport, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));
        backup.CheckSecretFile(BACKUP, /* expectSecret */ true);

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoSecrets(true), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(ExcludesSecretsAtExport, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE).NoSecrets(true));
        backup.CheckSecretFile(BACKUP, /* expectSecret */ false);

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(CancelsImportWithoutAclWhenBackupContainsSecrets, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoACL(true), EStatus::CANCELLED);
        backup.CheckRestoredSecret(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(RestoresWithoutAclWhenSecretsAreExplicitlyExcluded, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoACL(true).NoSecrets(true), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(RestoresWithoutAclWhenBackupContainsNoSecrets, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE).NoSecrets(true));

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoACL(true), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(RestoresWithoutAclWhenFilterExcludesSecrets, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoACL(true).AppendExcludeRegexp("secret"), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(RestoresWithoutAclWhenSecretImportFlagIsDisabled, IsFs) {
        TSdkSecretBackup<IsFs> backup(MakeSdkBackupConfig());
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));
        backup.FeatureFlags().SetEnableSecretsImport(false);

        backup.Restore(backup.ImportSettings(BACKUP, RESTORED).NoACL(true), EStatus::SUCCESS);
        backup.CheckRestoredObjects(/* expectSecret */ false);
    }

    Y_UNIT_TEST_TWIN(OmitsSecretsWhenSecretExportFlagIsDisabled, IsFs) {
        auto config = MakeSdkBackupConfig();
        config.MutableFeatureFlags()->SetEnableSecretsExport(false);
        config.MutableFeatureFlags()->SetEnablePermissionsExport(false);
        TSdkSecretBackup<IsFs> backup(std::move(config));
        backup.CreateSourceDirectory();
        backup.CreateSourceSecret();
        backup.CreateSourceTable();

        backup.Export(backup.ExportSettings(BACKUP, SOURCE));
        backup.CheckSecretFile(BACKUP, /* expectSecret */ false);
    }
}

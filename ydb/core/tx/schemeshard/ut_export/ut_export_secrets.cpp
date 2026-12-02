#include "secrets_backup_helpers.h"

using namespace NSecretBackupTests;

namespace {

TString ReadBackupFile(const TString& content, const bool encrypted) {
    if (!encrypted) {
        return content;
    }
    auto [plain, iv] = NKikimr::NBackup::TEncryptedFileDeserializer::DecryptFullFile(
        NKikimr::NBackup::TEncryptionKey(ENCRYPTION_KEY), TBuffer(content.data(), content.size()));
    return TString(plain.Data(), plain.Size());
}

void CheckSecretDescription(const TString& payload) {
    NKikimrSchemeOp::TSecretDescription secret;
    UNIT_ASSERT(NYdb::NBackup::ParseProto(payload, secret));
    UNIT_ASSERT(secret.HasValue());
    UNIT_ASSERT_VALUES_EQUAL(secret.GetValue(), SECRET_VALUE);
    UNIT_ASSERT(!secret.HasName());
    UNIT_ASSERT(!secret.HasVersion());
}

void CheckSecretPermissions(const TString& payload, const Ydb::Scheme::ModifyPermissionsRequest& expected) {
    Ydb::Scheme::ModifyPermissionsRequest permissions;
    UNIT_ASSERT(NYdb::NBackup::ParseProto(payload, permissions));
    UNIT_ASSERT(google::protobuf::util::MessageDifferencer::Equals(expected, permissions));
}

template <bool IsFs>
void CheckBackupContainsSecret(const bool encrypted, const bool inheritPermissions) {
    TSecretBackupEnv t(/* setupKqp */ false);
    const TString secretName = inheritPermissions ? "with_inherited_permissions" : "without_inherited_permissions";
    const TString sourcePath = TStringBuilder() << "/MyRoot/" << secretName;
    t.CreateSecret(secretName, OWNER_SID, inheritPermissions, "/MyRoot");
    GrantPathAccess(t, secretName, EXPORTER_SID, NACLib::SelectRow);
    const auto expected = NKikimr::NDataShard::GenYdbPermissions(
        DescribePath(t.Runtime, sourcePath).GetPathDescription());
    UNIT_ASSERT(expected);
    auto exportRequest = t.BuildExportRequest<IsFs>(/* noSecrets */ false, encrypted, sourcePath);
    const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
    UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::SUCCESS, operation.ShortDebugString());
    t.Wait();

    const auto files = t.Files<IsFs>();
    const TString secretFile = encrypted ? "secret.pb.enc" : "secret.pb";
    TString prefix;
    for (const auto& [path, content] : files) {
        if (path.EndsWith("/" + secretFile)) {
            prefix = path.substr(0, path.size() - secretFile.size());
        }
    }
    UNIT_ASSERT(prefix);
    CheckSecretDescription(ReadBackupFile(files.at(prefix + secretFile), encrypted));
    const TString permissionsFile = encrypted ? "permissions.pb.enc" : "permissions.pb";
    CheckSecretPermissions(ReadBackupFile(files.at(prefix + permissionsFile), encrypted), *expected);
}

void CheckExportUnauthorized(TSecretBackupEnv& t, Ydb::Export::ExportToS3Request request) {
    const auto operation = t.Call(std::move(request), EXPORTER_SID, /* groups */ {});
    UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::UNAUTHORIZED, operation.ShortDebugString());
    UNIT_ASSERT_VALUES_EQUAL(t.CreateRequests, 0);
}

} // namespace

Y_UNIT_TEST_SUITE(TSchemaSecretsExport) {
    Y_UNIT_TEST(SecretRequiresPermissionsExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.Runtime.GetAppData().FeatureFlags.SetEnablePermissionsExport(false);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::PRECONDITION_FAILED);
        UNIT_ASSERT_VALUES_EQUAL(t.CreateRequests, 1);
    }

    Y_UNIT_TEST_QUAD(BackupContainsSecretAndPermissions, IsFs, InheritPermissions) {
        CheckBackupContainsSecret<IsFs>(/* encrypted */ false, InheritPermissions);
    }

    Y_UNIT_TEST_QUAD(EncryptedBackupContainsSecretAndPermissions, IsFs, InheritPermissions) {
        CheckBackupContainsSecret<IsFs>(/* encrypted */ true, InheritPermissions);
    }

    Y_UNIT_TEST(SecretEmptyValue) {
        TSecretBackupEnv t(/* setupKqp */ false);
        TestAlterSecret(t.Runtime, ++t.TxId, "/MyRoot", R"(Name: "secret" Value: "")");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
        NKikimrSchemeOp::TSecretDescription secret;
        UNIT_ASSERT(NYdb::NBackup::ParseProto(t.Files<false>().at("/backup/secret/secret.pb"), secret));
        UNIT_ASSERT(secret.HasValue());
        UNIT_ASSERT(secret.GetValue().empty());
    }
}

Y_UNIT_TEST_SUITE(TSchemaSecretsExportSelection) {
    Y_UNIT_TEST_QUAD(NoSecretsSelection, SecretsEnabled, IsFs) {
        for (const bool noSecrets : {false, true}) {
            TSecretBackupEnv t(/* setupKqp */ false);
            TestCreateView(t.Runtime, ++t.TxId, "/MyRoot", R"(Name: "view" QueryText: "SELECT 1")");
            t.Env->TestWaitNotification(t.Runtime, t.TxId);
            t.Runtime.GetAppData().FeatureFlags.SetEnableSecretsExport(SecretsEnabled);
            auto request = t.BuildExportRequest<IsFs>(noSecrets, /* encrypted */ false, "/MyRoot");
            const auto operation = t.Call(std::move(request), OWNER_SID, /* groups */ {});
            UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::SUCCESS, operation.ShortDebugString());
            t.Wait();
            bool found = false;
            for (const auto& [path, _] : t.Files<IsFs>()) {
                found |= path.EndsWith("/secret.pb");
            }
            UNIT_ASSERT_VALUES_EQUAL(found, SecretsEnabled && !noSecrets);
        }
    }

    Y_UNIT_TEST_QUAD(SecretExclusionLeavesNoExportItems, SecretsEnabled, IsFs) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.Runtime.GetAppData().FeatureFlags.SetEnableSecretsExport(SecretsEnabled);
        auto request = t.BuildExportRequest<IsFs>(SecretsEnabled, /* encrypted */ false, "/MyRoot");
        const auto operation = t.Call(std::move(request), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::BAD_REQUEST);
        UNIT_ASSERT_VALUES_EQUAL(operation.issues_size(), 1);
        UNIT_ASSERT_VALUES_EQUAL(operation.issues(0).message(), "Nothing to export");
        UNIT_ASSERT_VALUES_EQUAL(t.CreateRequests, 0);
    }

    Y_UNIT_TEST_QUAD(ExcludedSecretsNeedNoAdditionalChecks, SecretsEnabled, IsFs) {
        TSecretBackupEnv t(/* setupKqp */ false);
        TestCreateView(t.Runtime, ++t.TxId, "/MyRoot", R"(Name: "view" QueryText: "SELECT 1")");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        t.Runtime.GetAppData().FeatureFlags.SetEnableSecretsExport(SecretsEnabled);
        t.Runtime.GetAppData().FeatureFlags.SetEnablePermissionsExport(false);
        t.GrantExportAccess(EXPORTER_SID);
        auto request = t.BuildExportRequest<IsFs>(SecretsEnabled, /* encrypted */ false, "/MyRoot");
        const auto operation = t.Call(std::move(request), EXPORTER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::SUCCESS, operation.ShortDebugString());
        t.Wait();
        for (const auto& [path, _] : t.Files<IsFs>()) {
            UNIT_ASSERT_C(!path.EndsWith("/secret.pb"), path);
        }
    }

    Y_UNIT_TEST(SecretRegexpExcludedBeforeAccessChecks) {
        TSecretBackupEnv t(/* setupKqp */ false);
        TestCreateView(t.Runtime, ++t.TxId, "/MyRoot", R"(Name: "view" QueryText: "SELECT 1")");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        t.GrantExportAccess(EXPORTER_SID);
        auto request = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot");
        request.mutable_settings()->add_exclude_regexps("secret");
        const auto operation = t.Call(std::move(request), EXPORTER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::SUCCESS, operation.ShortDebugString());
        t.Wait();
    }

    Y_UNIT_TEST(SecretDependencyDoesNotExpandExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        TestCreateExternalDataSource(t.Runtime, ++t.TxId, "/MyRoot", R"(
            Name: "source"
            SourceType: "ObjectStorage"
            Location: "https://s3.cloud.net/bucket"
            Auth { Aws {
                AwsAccessKeyIdSecretName: "/MyRoot/secret"
                AwsSecretAccessKeySecretName: "/MyRoot/secret"
                AwsRegion: "ru-central-1"
            } }
        )");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        t.Runtime.GetAppData().FeatureFlags.SetEnableSecretsExport(false);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/source");
        const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL_C(operation.status(), Ydb::StatusIds::SUCCESS, operation.ShortDebugString());
        t.Wait();
        for (const auto& [path, _] : t.Files<false>()) {
            UNIT_ASSERT(!path.Contains("secret.pb"));
        }
    }

    Y_UNIT_TEST(SecretExportToYtRemainsUnsupported) {
        TSecretBackupEnv t(/* setupKqp */ false);
        TestExport(t.Runtime, ++t.TxId, "/MyRoot", R"(
            ExportToYtSettings {
                host: "localhost"
                items { source_path: "/MyRoot/secret" destination_path: "//secret" }
            }
        )", /* userSID */ "", /* peerName */ "", Ydb::StatusIds::BAD_REQUEST);
    }

}

Y_UNIT_TEST_SUITE(TSchemaSecretsExportAccess) {
    Y_UNIT_TEST(SecretOwnerNeedsNoFullDatabaseAccess) {
        TSecretBackupEnv t(/* setupKqp */ false);
        const auto root = DescribePath(t.Runtime, "/MyRoot").GetPathDescription().GetSelf();
        NACLib::TSecurityObject security(root.GetOwner(), true);
        UNIT_ASSERT(security.MutableACL()->ParseFromString(root.GetEffectiveACL()));
        const NACLib::TUserToken owner(OWNER_SID, {});
        UNIT_ASSERT(!security.CheckAccess(NACLib::GenericFull, owner));
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        UNIT_ASSERT_VALUES_EQUAL(t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {}).status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
    }

    Y_UNIT_TEST(FullDatabaseAccessAllowsExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantRoot(EXPORTER_SID, NACLib::GenericFull);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        UNIT_ASSERT_VALUES_EQUAL(t.Call(std::move(exportRequest), EXPORTER_SID, /* groups */ {}).status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
    }

    Y_UNIT_TEST(GroupFullDatabaseAccessAllowsExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantRoot("backup-group", NACLib::GenericFull);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        UNIT_ASSERT_VALUES_EQUAL(t.Call(std::move(exportRequest), EXPORTER_SID, {"backup-group"}).status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
    }

    Y_UNIT_TEST(SelectRowDoesNotAllowExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantExportAccess(EXPORTER_SID);
        GrantPathAccess(t, "secret", EXPORTER_SID, NACLib::SelectRow);
        CheckExportUnauthorized(t, t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret"));
    }

    Y_UNIT_TEST(FullAccessToSecretDoesNotAllowExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantExportAccess(EXPORTER_SID);
        GrantPathAccess(t, "secret", EXPORTER_SID, NACLib::GenericFull);
        CheckExportUnauthorized(t, t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret"));
    }

    Y_UNIT_TEST(MustOwnEverySelectedSecret) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantExportAccess(EXPORTER_SID);
        t.CreateSecret("owned", EXPORTER_SID, /* inherit */ false, "/MyRoot");
        auto request = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        auto* item = request.mutable_settings()->add_items();
        item->set_source_path("/MyRoot/owned");
        item->set_destination_prefix("owned");
        CheckExportUnauthorized(t, std::move(request));
    }

    Y_UNIT_TEST(FullAccessToDirectoryDoesNotAllowExport) {
        TSecretBackupEnv t(/* setupKqp */ false);
        t.GrantExportAccess(EXPORTER_SID);
        TestMkDir(t.Runtime, ++t.TxId, "/MyRoot", "other");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        GrantPathAccess(t, "other", EXPORTER_SID, NACLib::GenericFull);
        CheckExportUnauthorized(t, t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret"));
    }

    Y_UNIT_TEST(SecretAnonymousExportIsDenied) {
        TSecretBackupEnv t(/* setupKqp */ false);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        const auto operation = t.Call(std::move(exportRequest), /* sid */ "", /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::UNAUTHORIZED);
        UNIT_ASSERT_VALUES_EQUAL(t.CreateRequests, 0);
    }
}

Y_UNIT_TEST_SUITE(TSchemaSecretsExportAudit) {
    Y_UNIT_TEST(SecretValueIsNotLoggedOrPersisted) {
        TSecretBackupEnv t(/* setupKqp */ false);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        UNIT_ASSERT_VALUES_EQUAL(t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {}).status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
        UNIT_ASSERT(!t.LogLines.empty());
        for (const auto& line : t.LogLines) {
            CheckSecretValueNotPresent(line);
        }
        for (const auto& line : t.AuditLines) {
            CheckSecretValueNotPresent(line);
        }
        CheckSecretValueNotPresent(TestGetExport(t.Runtime, t.ExportId, "/MyRoot", Ydb::StatusIds::SUCCESS).ShortDebugString());
        for (const auto& [path, content] : t.Files<false>()) {
            if (path.EndsWith("metadata.json") || path.Contains("SchemaMapping")) {
                CheckSecretValueNotPresent(content);
            }
        }
    }

    Y_UNIT_TEST(SecretAuditPrecedesValueUpload) {
        TSecretBackupEnv t(/* setupKqp */ false);
        bool valueUploadSeen = false;
        using TPut = NKikimr::NWrappers::TEvExternalStorage::TEvPutObjectRequest;
        auto observer = t.Runtime.AddObserver<TPut>([&](auto& ev) {
            if (TString(ev->Get()->Request.GetKey()).EndsWith("/secret.pb")) {
                valueUploadSeen = true;
                const auto audit = NKikimr::Tests::FindAuditLine(t.AuditLines, "operation=EXPORT SECRET");
                UNIT_ASSERT_STRING_CONTAINS(audit, "subject=owner@builtin");
                UNIT_ASSERT_STRING_CONTAINS(audit, "path=/MyRoot/secret");
                UNIT_ASSERT_STRING_CONTAINS(audit, TStringBuilder() << "id=" << t.ExportId);
            }
        });
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::SUCCESS);
        t.Wait();
        UNIT_ASSERT(valueUploadSeen);
        NKikimr::Tests::FindAuditLine(t.AuditLines, "operation=EXPORT SECRET");
    }

    Y_UNIT_TEST(SecretAuditSurvivesLaterUploadFailure) {
        using namespace NKikimr::NWrappers::NExternalStorage;
        TSecretBackupEnv t(/* setupKqp */ false);
        auto observer = t.Runtime.AddObserver<TEvPutObjectRequest>([&](auto& ev) {
            const TString key(ev->Get()->Request.GetKey());
            if (!key.EndsWith("/permissions.pb")) {
                return;
            }
            Aws::Client::AWSError<Aws::S3::S3Errors> error(
                Aws::S3::S3Errors::ACCESS_DENIED, "AccessDenied", "Injected permissions upload failure", false);
            error.SetResponseCode(Aws::Http::HttpResponseCode::FORBIDDEN);
            t.Runtime.Send(new IEventHandle(ev->Sender, ev->Recipient,
                new TEvPutObjectResponse(key, TEvPutObjectResponse::TOutcome(std::move(error)))), 0, true);
            ev.Reset();
        });
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        const auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::SUCCESS);
        t.Env->TestWaitNotification(t.Runtime, t.ExportId);
        TestGetExport(t.Runtime, t.ExportId, "/MyRoot", Ydb::StatusIds::CANCELLED);
        UNIT_ASSERT(t.Files<false>().contains("/backup/secret/secret.pb"));
        NKikimr::Tests::FindAuditLine(t.AuditLines, "operation=EXPORT SECRET");
    }
}

Y_UNIT_TEST_SUITE(TSchemaSecretsExportRecovery) {
    Y_UNIT_TEST(RebootSeesSecretUpdate) {
        TSecretBackupEnv t(/* setupKqp */ false);
        NActors::TBlockEvents<TEvPrivate::TEvExportSchemeUploadResult> blocked(t.Runtime);
        auto exportRequest = t.BuildExportRequest<false>(/* noSecrets */ false, /* encrypted */ false, "/MyRoot/secret");
        auto operation = t.Call(std::move(exportRequest), OWNER_SID, /* groups */ {});
        UNIT_ASSERT_VALUES_EQUAL(operation.status(), Ydb::StatusIds::SUCCESS);
        t.Runtime.WaitFor("secret uploaded", [&] { return !blocked.empty(); });
        TestAlterSecret(t.Runtime, ++t.TxId, "/MyRoot", R"(Name: "secret" Value: "updated-value")");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        NACLib::TDiffACL acl;
        TestModifyACL(t.Runtime, ++t.TxId, "/MyRoot", "secret", acl.SerializeAsString(), "new-owner@builtin");
        t.Env->TestWaitNotification(t.Runtime, t.TxId);
        const auto expected = NKikimr::NDataShard::GenYdbPermissions(
            DescribePath(t.Runtime, "/MyRoot/secret").GetPathDescription());
        blocked.Stop();
        RebootTablet(t.Runtime, TTestTxConfig::SchemeShard, t.Runtime.AllocateEdgeActor());
        t.Wait();
        blocked.Unblock();
        TestGetExport(t.Runtime, t.ExportId, "/MyRoot", Ydb::StatusIds::SUCCESS);
        size_t attempts = 0;
        for (const auto& line : t.AuditLines) {
            attempts += TString(line).Contains("operation=EXPORT SECRET");
        }
        UNIT_ASSERT_GE(attempts, 2);
        const auto files = t.Files<false>();
        NKikimrSchemeOp::TSecretDescription secret;
        UNIT_ASSERT(NYdb::NBackup::ParseProto(files.at("/backup/secret/secret.pb"), secret));
        UNIT_ASSERT_VALUES_EQUAL(secret.GetValue(), "updated-value");
        Ydb::Scheme::ModifyPermissionsRequest permissions;
        UNIT_ASSERT(NYdb::NBackup::ParseProto(files.at("/backup/secret/permissions.pb"), permissions));
        UNIT_ASSERT(google::protobuf::util::MessageDifferencer::Equals(*expected, permissions));
    }
}

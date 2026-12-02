#include "import.h"

#include <ydb/core/base/appdata.h>
#include <ydb/public/api/protos/ydb_import.pb.h>

namespace NKikimr::NBackup {

bool ShouldImportSecrets(const Ydb::Import::ImportFromS3Settings& settings, const TAppData& appData) {
    return appData.FeatureFlags.GetEnableSecretsImport()
        && !settings.no_secrets();
}

bool ShouldImportSecrets(const Ydb::Import::ImportFromFsSettings& settings, const TAppData& appData) {
    return appData.FeatureFlags.GetEnableSecretsImport()
        && !settings.no_secrets();
}

} // namespace NKikimr::NBackup

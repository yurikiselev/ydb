#pragma once

#include <ydb/core/base/appdata_fwd.h>

namespace Ydb::Import {
    class ImportFromS3Settings;
    class ImportFromFsSettings;
}

namespace NKikimr::NBackup {

bool ShouldImportSecrets(const Ydb::Import::ImportFromS3Settings& settings, const TAppData& appData);
bool ShouldImportSecrets(const Ydb::Import::ImportFromFsSettings& settings, const TAppData& appData);

} // namespace NKikimr::NBackup

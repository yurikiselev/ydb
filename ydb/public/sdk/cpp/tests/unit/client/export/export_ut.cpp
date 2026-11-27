#include <ydb/public/sdk/cpp/include/ydb-cpp-sdk/client/export/export.h>

#include <ydb/public/api/grpc/ydb_export_v1.grpc.pb.h>
#include <ydb/public/api/protos/ydb_export.pb.h>

#include <ydb/library/testlib/helpers.h>

#include <library/cpp/testing/unittest/registar.h>

#include <util/generic/scope.h>

#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>

#include <mutex>
#include <string>

namespace NYdb::inline Dev::NExport {
namespace {

class TMockExportService final : public Ydb::Export::V1::ExportService::Service {
public:
    grpc::Status ExportToS3(grpc::ServerContext*, const Ydb::Export::ExportToS3Request* request,
        Ydb::Export::ExportToS3Response* response) override
    {
        return Respond<Ydb::Export::ExportToS3Metadata>(*request, *response, "s3");
    }

    grpc::Status ExportToFs(grpc::ServerContext*, const Ydb::Export::ExportToFsRequest* request,
        Ydb::Export::ExportToFsResponse* response) override
    {
        return Respond<Ydb::Export::ExportToFsMetadata>(*request, *response, "fs");
    }

    template <typename TRequest>
    TRequest GetRequest() {
        std::lock_guard lock(Mutex_);
        TRequest request;
        UNIT_ASSERT(request.ParseFromString(Request_));
        return request;
    }

private:
    template <typename TMetadata, typename TRequest, typename TResponse>
    grpc::Status Respond(const TRequest& request, TResponse& response, const char* kind) {
        {
            std::lock_guard lock(Mutex_);
            Request_ = request.SerializeAsString();
        }
        TMetadata metadata;
        *metadata.mutable_settings() = request.settings();
        metadata.set_progress(Ydb::Export::ExportProgress::PROGRESS_DONE);
        auto* operation = response.mutable_operation();
        operation->set_ready(true);
        operation->set_status(Ydb::StatusIds::SUCCESS);
        operation->set_id(std::string("ydb://export/6?id=1&kind=") + kind);
        operation->mutable_metadata()->PackFrom(metadata);
        return grpc::Status::OK;
    }

private:
    std::mutex Mutex_;
    std::string Request_;
};

void CheckNoSecrets(const bool isFs) {
    int port = 0;
    TMockExportService service;
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    UNIT_ASSERT(server);

    TDriverConfig driverConfig;
    driverConfig
        .SetEndpoint("127.0.0.1:" + std::to_string(port))
        .SetDiscoveryMode(EDiscoveryMode::Off);
    TDriver driver(driverConfig);
    Y_DEFER {
        driver.Stop(true);
    };
    TExportClient client(driver);
    const auto checkRequest = [](const auto& request, const bool noSecrets) {
        UNIT_ASSERT_VALUES_EQUAL(request.settings().no_secrets(), noSecrets);
    };
    const auto checkResponse = [](const auto& response, const bool noSecrets) {
        UNIT_ASSERT_C(response.Status().IsSuccess(), response.Status().GetIssues().ToString());
        UNIT_ASSERT_VALUES_EQUAL(response.Metadata().Settings.NoSecrets_, noSecrets);
    };

    for (const bool noSecrets : {false, true}) {
        if (isFs) {
            TExportToFsSettings settings;
            settings
                .BasePath("/backup")
                .AppendItem({"/db/secret", "secret"})
                .NoSecrets(noSecrets);
            auto future = client.ExportToFs(settings);
            UNIT_ASSERT(future.Wait(TDuration::Seconds(10)));
            const auto response = future.ExtractValueSync();
            const auto request = service.GetRequest<Ydb::Export::ExportToFsRequest>();
            checkRequest(request, noSecrets);
            checkResponse(response, noSecrets);
        } else {
            TExportToS3Settings settings;
            settings
                .Endpoint("s3.example.org")
                .Bucket("backup")
                .AccessKey("access")
                .SecretKey("key")
                .AppendItem({"/db/secret", "secret"})
                .NoSecrets(noSecrets);
            auto future = client.ExportToS3(settings);
            UNIT_ASSERT(future.Wait(TDuration::Seconds(10)));
            const auto response = future.ExtractValueSync();
            const auto request = service.GetRequest<Ydb::Export::ExportToS3Request>();
            checkRequest(request, noSecrets);
            checkResponse(response, noSecrets);
        }
    }
}

} // namespace

Y_UNIT_TEST_SUITE(ExportSettings) {
    Y_UNIT_TEST_TWIN(NoSecretsInRequestsAndMetadata, IsFs) {
        CheckNoSecrets(/* isFs */ IsFs);
    }
}

} // namespace NYdb::NExport

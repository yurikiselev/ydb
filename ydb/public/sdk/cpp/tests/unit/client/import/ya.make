UNITTEST()

SIZE(MEDIUM)

SRCS(
    import_ut.cpp
)

PEERDIR(
    contrib/libs/grpc
    ydb/public/api/grpc
    ydb/public/api/protos
    ydb/public/sdk/cpp/src/client/driver
    ydb/public/sdk/cpp/src/client/import
)

END()

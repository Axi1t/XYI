module Corsairs.AccountServer.Program

open Microsoft.AspNetCore.Builder
open Microsoft.AspNetCore.Hosting
open Microsoft.AspNetCore.Server.Kestrel.Core
open Microsoft.Extensions.DependencyInjection
open Microsoft.Extensions.Configuration
open Corsairs.AccountServer.Config
open Corsairs.AccountServer.Services
open Corsairs.AccountServer.Grpc
open Corsairs.Platform.Database
open Corsairs.Platform.Shared.Hosting

[<EntryPoint>]
let main args =
    let builder = ServerHost.createWebBuilder args

    // Конфигурация
    builder.Services.Configure<AccountServerConfig>(builder.Configuration.GetSection("AccountServer")) |> ignore

    // База данных
    let dbConfig = builder.Configuration.GetSection("Database")
    let provider = DatabaseServiceExtensions.ParseProvider(dbConfig["Provider"])
    let connName = dbConfig["ConnectionName"] |> Option.ofObj |> Option.defaultValue "AccountDb"
    // AUD-021: Allow connection string override via env var (secrets management)
    let envConn = System.Environment.GetEnvironmentVariable("ACCOUNT_DB_CONN")
    let connStr =
        match envConn with
        | null | "" -> builder.Configuration.GetConnectionString(connName)
        | v -> v
    // AUD-021: Startup validation — reject insecure TLS config
    if connStr <> null && connStr.Contains("TrustServerCertificate=True", System.StringComparison.OrdinalIgnoreCase) then
        failwith "FATAL: TrustServerCertificate=True is not allowed. Set TrustServerCertificate=False or use ACCOUNT_DB_CONN env var."
    builder.Services.AddAccountDatabase(provider, connStr) |> ignore

    // Сервисы
    builder.Services.AddSingleton<AuthService>() |> ignore
    builder.Services.AddSingleton<GroupServerRegistry>() |> ignore

    // HostedService (диспатч команд через паттерн-матчинг)
    builder.Services.AddHostedService<AccountHostedService>() |> ignore

    // gRPC
    builder.Services.AddGrpc() |> ignore

    // Kestrel — HTTP/2 для gRPC
    let grpcPort =
        match builder.Configuration.GetSection("AccountServer")["GrpcPort"] with
        | null | "" -> 15000
        | v -> int v
    builder.WebHost.ConfigureKestrel(fun opts ->
        opts.ListenAnyIP(grpcPort, fun lo -> lo.Protocols <- HttpProtocols.Http2))
    |> ignore

    let app = builder.Build()
    app.MapGrpcService<AccountGrpcService>() |> ignore
    app.Run()
    0

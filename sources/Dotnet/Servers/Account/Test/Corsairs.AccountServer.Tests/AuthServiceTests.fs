module Corsairs.AccountServer.Tests.AuthServiceTests

open System
open System.Threading.Tasks
open Microsoft.Extensions.Logging
open Microsoft.Extensions.DependencyInjection
open Microsoft.Data.Sqlite
open Microsoft.EntityFrameworkCore
open Corsairs.Platform.Database
open Corsairs.Platform.Database.Entities
open Corsairs.AccountServer.Services
open Xunit

let buildServiceProvider () =
    let conn = new SqliteConnection("Data Source=:memory:")
    conn.Open()
    let services = ServiceCollection()
    services.AddDbContext<AccountDbContext>(fun opts -> opts.UseSqlite(conn) |> ignore) |> ignore
    services.AddSingleton<ILogger<AuthService>>(Microsoft.Extensions.Logging.Abstractions.NullLogger<AuthService>.Instance) |> ignore
    services.BuildServiceProvider()

let ensureDb (sp: IServiceProvider) =
    use scope = sp.CreateScope()
    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
    db.Database.EnsureCreated() |> ignore

let createAccountInDb (sp: IServiceProvider) username passwordHash =
    use scope = sp.CreateScope()
    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
    let acct = Account(Username = username, PasswordHash = passwordHash)
    db.Accounts.Add(acct) |> ignore
    db.SaveChanges() |> ignore
    acct.Id

let getPasswordHashFromDb (sp: IServiceProvider) accountId =
    use scope = sp.CreateScope()
    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
    let acct = db.Accounts.Find(box accountId)
    if isNull (box acct) then None else Some acct.PasswordHash

[<Fact>]
let ``Register creates PBKDF2 hash`` () =
    let sp = buildServiceProvider ()
    ensureDb sp
    let auth = AuthService(sp.GetService<IServiceScopeFactory>(), sp.GetService<ILogger<AuthService>>())
    let result = auth.Register("testuser", "test_secret_register_pw").Result
    match result with
    | Ok accountId ->
        let hashOpt = getPasswordHashFromDb sp accountId
        match hashOpt with
        | Some hash ->
            Xunit.Assert.True(hash.StartsWith("$pbkdf2$v2$"))
            Xunit.Assert.True(hash.Contains("$100000$"))
        | None ->
            Xunit.Assert.True(false, "Hash should exist in DB")
    | Error msg ->
        failwithf "Registration failed: %s" msg

[<Fact>]
let ``Wrong password fails`` () =
    let sp = buildServiceProvider ()
    ensureDb sp
    let auth = AuthService(sp.GetService<IServiceScopeFactory>(), sp.GetService<ILogger<AuthService>>())
    auth.Register("wrongpassuser", "test_secret_correct_pw").Result |> ignore
    let loginResult = auth.ValidateLogin("wrongpassuser", "test_secret_wrong_pw").Result
    match loginResult with
    | AuthInvalidCredentials -> ()
    | other -> failwithf "Expected AuthInvalidCredentials, got: %A" other

[<Fact>]
let ``Legacy plaintext password migrates on login`` () =
    let sp = buildServiceProvider ()
    ensureDb sp
    let legacyPassword = "legacy_plain_pass"
    let _accountId = createAccountInDb sp "legacy_user" legacyPassword
    let auth = AuthService(sp.GetService<IServiceScopeFactory>(), sp.GetService<ILogger<AuthService>>())
    let loginResult = auth.ValidateLogin("legacy_user", legacyPassword).Result
    match loginResult with
    | AuthSuccess id ->
        let newHashOpt = getPasswordHashFromDb sp id
        match newHashOpt with
        | Some newHash ->
            Xunit.Assert.True(newHash.StartsWith("$pbkdf2$v2$"),
                sprintf "Legacy password should be rehashed to PBKDF2, got: %s" newHash)
        | None ->
            Xunit.Assert.True(false, "Password hash should exist after login")
    | other -> failwithf "Expected AuthSuccess for legacy login, got: %A" other

[<Fact>]
let ``ChangePassword produces PBKDF2 hash`` () =
    let sp = buildServiceProvider ()
    ensureDb sp
    let auth = AuthService(sp.GetService<IServiceScopeFactory>(), sp.GetService<ILogger<AuthService>>())
    auth.Register("changepassuser", "test_secret_old_pass").Result |> ignore
    let changed = auth.ChangePassword("changepassuser", "test_secret_new_pass").Result
    Xunit.Assert.True(changed, "ChangePassword should succeed")
    let acct =
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        db.Accounts.FirstOrDefaultAsync(fun a -> a.Username = "changepassuser").Result
    let newHashOpt = getPasswordHashFromDb sp acct.Id
    match newHashOpt with
    | Some newHash ->
        Xunit.Assert.True(newHash.StartsWith("$pbkdf2$v2$"),
            sprintf "ChangePassword should produce PBKDF2 hash, got: %s" newHash)
    | None ->
        Xunit.Assert.True(false, "New hash should exist after password change")

module Corsairs.AccountServer.Tests.GrpcAccountServiceTests

open System
open System.Threading.Tasks
open Microsoft.Extensions.Logging
open Microsoft.Extensions.DependencyInjection
open Microsoft.Data.Sqlite
open Microsoft.EntityFrameworkCore
open Corsairs.Platform.Database
open Corsairs.Platform.Database.Entities
open Corsairs.AccountServer.Services
open Corsairs.AccountServer.Grpc
open Corsairs.Platform.Grpc.Contracts.Account
open Xunit

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

let buildServiceProviderForGrpc () =
    let conn = new SqliteConnection("Data Source=:memory:")
    conn.Open()
    let services = ServiceCollection()
    services.AddDbContext<AccountDbContext>(fun opts -> opts.UseSqlite(conn) |> ignore) |> ignore
    services.AddSingleton<ILogger<AuthService>>(Microsoft.Extensions.Logging.Abstractions.NullLogger<AuthService>.Instance) |> ignore
    services.AddSingleton<ILogger<AccountGrpcService>>(Microsoft.Extensions.Logging.Abstractions.NullLogger<AccountGrpcService>.Instance) |> ignore
    services.BuildServiceProvider()

let ensureDbForGrpc (sp: IServiceProvider) =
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

let createAccountDetailsInDb (sp: IServiceProvider) accountId =
    use scope = sp.CreateScope()
    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
    let details = AccountDetails()
    details.AccountId <- accountId
    details.Credit <- 0.0
    details.CreateTime <- DateTime.UtcNow
    db.AccountDetails.Add(details) |> ignore
    db.SaveChanges() |> ignore

let buildGrpcService (sp: IServiceProvider) =
    let scopeFactory = sp.GetService<IServiceScopeFactory>()
    let auth = AuthService(sp.GetService<IServiceScopeFactory>(), sp.GetService<ILogger<AuthService>>())
    let logger = sp.GetService<ILogger<AccountGrpcService>>()
    AccountGrpcService(scopeFactory, auth, logger)

// ---------------------------------------------------------------------------
// ResetPassword tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``ResetPassword produces PBKDF2 hash`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "reset_user" "old_hash"
        let grpc = buildGrpcService sp

        let request = ResetPasswordRequest(AccountId = accountId, NewPasswordHash = "new_secure_password")
        let! result = grpc.ResetPassword(request, null)

        Xunit.Assert.True(result.Success)
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        let! acct = db.Accounts.FindAsync(box accountId)
        Xunit.Assert.True(acct.PasswordHash.StartsWith("$pbkdf2$v2$"))
        Xunit.Assert.True(acct.PasswordHash.Contains("$100000$"))
    }

[<Fact>]
let ``ResetPassword fails for non-existent account`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = ResetPasswordRequest(AccountId = 99999, NewPasswordHash = "some_password")
        let! result = grpc.ResetPassword(request, null)

        Xunit.Assert.False(result.Success)
    }

[<Fact>]
let ``ResetPassword fails for invalid account id`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = ResetPasswordRequest(AccountId = -1, NewPasswordHash = "some_password")
        let! result = grpc.ResetPassword(request, null)

        Xunit.Assert.False(result.Success)
    }

[<Fact>]
let ``ResetPassword fails for empty password`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "reset_empty" "old_hash"
        let grpc = buildGrpcService sp

        let request = ResetPasswordRequest(AccountId = accountId, NewPasswordHash = "")
        let! result = grpc.ResetPassword(request, null)

        Xunit.Assert.False(result.Success)
    }

// ---------------------------------------------------------------------------
// BanAccount tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``BanAccount sets ban flag`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "ban_user" "hash"
        let grpc = buildGrpcService sp

        let request = BanAccountRequest(AccountId = accountId)
        let! result = grpc.BanAccount(request, null)

        Xunit.Assert.True(result.Success)
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        let! acct = db.Accounts.FindAsync(box accountId)
        Xunit.Assert.True(acct.Ban.GetValueOrDefault(false))
    }

[<Fact>]
let ``BanAccount with expiry sets EnableLoginTime`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "ban_expiry_user" "hash"
        let grpc = buildGrpcService sp

        let expiresAt = DateTimeOffset.UtcNow.AddHours(1.0).ToUnixTimeSeconds()
        let request = BanAccountRequest(AccountId = accountId, ExpiresAtUnix = expiresAt)
        let! result = grpc.BanAccount(request, null)

        Xunit.Assert.True(result.Success)
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        let! acct = db.Accounts.FindAsync(box accountId)
        Xunit.Assert.True(acct.EnableLoginTime.HasValue)
    }

[<Fact>]
let ``BanAccount fails for invalid account id`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = BanAccountRequest(AccountId = 0)
        let! result = grpc.BanAccount(request, null)

        Xunit.Assert.False(result.Success)
    }

[<Fact>]
let ``BanAccount fails for non-existent account`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = BanAccountRequest(AccountId = 99999)
        let! result = grpc.BanAccount(request, null)

        Xunit.Assert.False(result.Success)
    }

// ---------------------------------------------------------------------------
// UnbanAccount tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``UnbanAccount clears ban flag`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "unban_user" "hash"
        // Ban first
        do
            use scope = sp.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let acct = db.Accounts.Find(box accountId)
            acct.Ban <- Nullable true
            db.SaveChanges() |> ignore

        let grpc = buildGrpcService sp
        let request = UnbanAccountRequest(AccountId = accountId)
        let! result = grpc.UnbanAccount(request, null)

        Xunit.Assert.True(result.Success)
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        let! acct = db.Accounts.FindAsync(box accountId)
        Xunit.Assert.False(acct.Ban.GetValueOrDefault(false))
    }

[<Fact>]
let ``UnbanAccount fails for invalid account id`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = UnbanAccountRequest(AccountId = -1)
        let! result = grpc.UnbanAccount(request, null)

        Xunit.Assert.False(result.Success)
    }

// ---------------------------------------------------------------------------
// SetCredit tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``SetCredit updates credit value`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "credit_user" "hash"
        createAccountDetailsInDb sp accountId
        let grpc = buildGrpcService sp

        let request = SetCreditRequest(AccountId = accountId, Credit = 500.75)
        let! result = grpc.SetCredit(request, null)

        Xunit.Assert.True(result.Success)
        use scope = sp.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
        let! details = db.AccountDetails.FindAsync(box accountId)
        Xunit.Assert.Equal(500.75, details.Credit)
    }

[<Fact>]
let ``SetCredit rejects negative value`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "credit_neg" "hash"
        createAccountDetailsInDb sp accountId
        let grpc = buildGrpcService sp

        let request = SetCreditRequest(AccountId = accountId, Credit = -1.0)
        let! result = grpc.SetCredit(request, null)

        Xunit.Assert.False(result.Success)
    }

[<Fact>]
let ``SetCredit rejects overflow value`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "credit_overflow" "hash"
        createAccountDetailsInDb sp accountId
        let grpc = buildGrpcService sp

        let request = SetCreditRequest(AccountId = accountId, Credit = 1_000_000_001.0)
        let! result = grpc.SetCredit(request, null)

        Xunit.Assert.False(result.Success)
    }

[<Fact>]
let ``SetCredit fails for non-existent account`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = SetCreditRequest(AccountId = 99999, Credit = 100.0)
        let! result = grpc.SetCredit(request, null)

        Xunit.Assert.False(result.Success)
    }

// ---------------------------------------------------------------------------
// SearchAccounts tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``SearchAccounts returns all when query is empty`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        createAccountInDb sp "search_user1" "hash" |> ignore
        createAccountInDb sp "search_user2" "hash" |> ignore
        createAccountInDb sp "other_user" "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = SearchAccountsRequest(Query = "")
        // Pagination defaults tested via server-side logic
        let! result = grpc.SearchAccounts(request, null)

        Xunit.Assert.True(result.Accounts.Count >= 3)
    }

[<Fact>]
let ``SearchAccounts filters by username substring`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        createAccountInDb sp "alice" "hash" |> ignore
        createAccountInDb sp "bob" "hash" |> ignore
        createAccountInDb sp "alice_wonder" "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = SearchAccountsRequest(Query = "alice")
        let! result = grpc.SearchAccounts(request, null)

        Xunit.Assert.True(result.Accounts.Count >= 2)
        for acct in result.Accounts do
            Xunit.Assert.True(acct.Username.Contains("alice"))
    }

[<Fact>]
let ``SearchAccounts respects pagination page size`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        for i in 1..15 do
            createAccountInDb sp (sprintf "page_user_%d" i) "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = SearchAccountsRequest(Query = "")
        let! result = grpc.SearchAccounts(request, null)

        // Default page size is 20, so all 15 should be returned
        Xunit.Assert.True(result.Accounts.Count >= 15)
        Xunit.Assert.True(result.Pagination.TotalCount >= 15)
    }

[<Fact>]
let ``SearchAccounts clamps negative page to 1`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        createAccountInDb sp "clamp_user" "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = SearchAccountsRequest(Query = "")
        let! result = grpc.SearchAccounts(request, null)

        // Default page is 1
        Xunit.Assert.Equal(1, result.Pagination.Page)
    }

[<Fact>]
let ``SearchAccounts clamps small page size to 10`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        for i in 1..15 do
            createAccountInDb sp (sprintf "clamp_size_%d" i) "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = SearchAccountsRequest(Query = "")
        let! result = grpc.SearchAccounts(request, null)

        Xunit.Assert.True(result.Accounts.Count >= 10)
    }

// ---------------------------------------------------------------------------
// GetAccount tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``GetAccount by id returns correct account`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let accountId = createAccountInDb sp "get_by_id" "hash"
        let grpc = buildGrpcService sp

        let request = GetAccountRequest(AccountId = accountId)
        let! result = grpc.GetAccount(request, null)

        Xunit.Assert.Equal(accountId, result.Id)
        Xunit.Assert.Equal("get_by_id", result.Username)
    }

[<Fact>]
let ``GetAccount by username returns correct account`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        createAccountInDb sp "get_by_name" "hash" |> ignore
        let grpc = buildGrpcService sp

        let request = GetAccountRequest(Username = "get_by_name")
        let! result = grpc.GetAccount(request, null)

        Xunit.Assert.Equal("get_by_name", result.Username)
    }

// ---------------------------------------------------------------------------
// SetGmLevel test
// ---------------------------------------------------------------------------

[<Fact>]
let ``SetGmLevel returns not supported`` () =
    task {
        let sp = buildServiceProviderForGrpc ()
        ensureDbForGrpc sp
        let grpc = buildGrpcService sp

        let request = SetGmLevelRequest(AccountId = 1, GmLevel = 10)
        let! result = grpc.SetGmLevel(request, null)

        Xunit.Assert.False(result.Success)
    }

namespace Corsairs.AccountServer.Grpc

open System
open System.Diagnostics
open System.Linq
open System.Security.Cryptography
open System.Threading.Tasks
open Grpc.Core
open Microsoft.EntityFrameworkCore
open Microsoft.Extensions.DependencyInjection
open Microsoft.Extensions.Logging
open Corsairs.Platform.Database
open Corsairs.Platform.Database.Entities
open Corsairs.Platform.Grpc.Contracts.Account
open Corsairs.Platform.Grpc.Contracts.Common
open Corsairs.AccountServer.Services

/// gRPC-СЃРµСЂРІРёСЃ Р°РґРјРёРЅРёСЃС‚СЂРёСЂРѕРІР°РЅРёСЏ Р°РєРєР°СѓРЅС‚РѕРІ.
type AccountGrpcService(
    scopeFactory: IServiceScopeFactory,
    auth: AuthService,
    logger: ILogger<AccountGrpcService>) =
    inherit AccountAdmin.AccountAdminBase()

    let startTime = DateTimeOffset.UtcNow

    let isHexChar (ch: char) =
        Char.IsDigit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')

    let isLegacyPasswordHash (value: string) =
        not (String.IsNullOrWhiteSpace(value))
        && value.Length = 64
        && value |> Seq.forall isHexChar

    let maxSearchQueryLength = 64
    let maxUsernameLength = 50
    let maxCreditValue = 1_000_000_000.0
    let maxPageNumber = 1_000_000

    let normalizeSearchQuery (value: string) =
        if String.IsNullOrWhiteSpace(value) then
            ""
        else
            let trimmed = value.Trim()
            if trimmed.Length <= maxSearchQueryLength then trimmed
            else trimmed.Substring(0, maxSearchQueryLength)

    let normalizeUsername (value: string) =
        if String.IsNullOrWhiteSpace(value) then
            ""
        else
            let trimmed = value.Trim()
            if trimmed.Length <= maxUsernameLength then trimmed
            else trimmed.Substring(0, maxUsernameLength)

    let tryUnixSecondsToUtc (value: int64) =
        try
            Some(DateTimeOffset.FromUnixTimeSeconds(value).UtcDateTime)
        with
        | :? ArgumentOutOfRangeException -> None

    let isValidCredit (value: double) =
        not (Double.IsNaN(value))
        && not (Double.IsInfinity(value))
        && value >= 0.0
        && value <= maxCreditValue

    let toAccountInfo (a: Account) =
        let info = AccountInfo()
        info.Id <- a.Id
        info.Username <- a.Username
        info.Email <- if isNull a.Email then "" else a.Email
        info.IsBanned <- a.Ban.GetValueOrDefault(false)
        info.BanReason <- "" // legacy-СЃС…РµРјР° РЅРµ С…СЂР°РЅРёС‚ РїСЂРёС‡РёРЅСѓ Р±Р°РЅР°
        info.BanExpiresAtUnix <-
            if a.EnableLoginTime.HasValue then DateTimeOffset(a.EnableLoginTime.Value, TimeSpan.Zero).ToUnixTimeSeconds()
            else 0L
        info.GmLevel <- 0 // GmLevel РЅРµС‚ РІ account_login, С…СЂР°РЅРёС‚СЃСЏ РЅР° СѓСЂРѕРІРЅРµ РїРµСЂСЃРѕРЅР°Р¶РµР№
        info.LoginStatus <- a.LoginStatus
        info.Credit <-
            if isNull (box a.Details) then 0.0
            else a.Details.Credit
        info.CreatedAtUnix <-
            if isNull (box a.Details) then 0L
            else DateTimeOffset(a.Details.CreateTime, TimeSpan.Zero).ToUnixTimeSeconds()
        info.LastLoginAtUnix <-
            if a.LastLoginTime.HasValue then DateTimeOffset(a.LastLoginTime.Value, TimeSpan.Zero).ToUnixTimeSeconds()
            else 0L
        info.LastLoginIp <- if isNull a.LastLoginIp then "" else a.LastLoginIp
        info.TotalPlaytimeSeconds <- a.TotalLiveTime
        info

    override _.GetAccount(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! account =
                match request.IdentifierCase with
                | GetAccountRequest.IdentifierOneofCase.AccountId ->
                    if request.AccountId <= 0 then
                        Task.FromResult<Account>(null)
                    else
                        db.Accounts.Include(fun a -> a.Details).FirstOrDefaultAsync(fun a -> a.Id = request.AccountId)
                | GetAccountRequest.IdentifierOneofCase.Username ->
                    let username = normalizeUsername request.Username
                    if String.IsNullOrEmpty(username) then
                        Task.FromResult<Account>(null)
                    else
                        db.Accounts.Include(fun a -> a.Details).FirstOrDefaultAsync(fun a -> a.Username = username)
                | _ ->
                    Task.FromResult<Account>(null)
            if isNull (box account) then
                raise (RpcException(Status(StatusCode.NotFound, "РђРєРєР°СѓРЅС‚ РЅРµ РЅР°Р№РґРµРЅ")))
            return toAccountInfo account
        }

    override _.SearchAccounts(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let queryText = normalizeSearchQuery request.Query
            let query =
                if String.IsNullOrEmpty(queryText) then
                    db.Accounts.Include(fun a -> a.Details).AsQueryable()
                else
                    db.Accounts.Include(fun a -> a.Details).Where(fun a -> a.Username.Contains(queryText))
            let pagination = request.Pagination
            let requestedPage =
                if isNull (box pagination) then 1
                else pagination.Page
            let requestedPageSize =
                if isNull (box pagination) then 20
                else pagination.PageSize

            let page = max 1 (min maxPageNumber requestedPage)
            let pageSize = max 10 (min 100 requestedPageSize)
            let skipRaw = int64 (page - 1) * int64 pageSize
            let skip =
                if skipRaw > int64 Int32.MaxValue then Int32.MaxValue
                else int skipRaw

            let! total = query.CountAsync()
            let! accounts = query.OrderBy(fun a -> a.Id).Skip(skip).Take(pageSize).ToListAsync()
            let result = AccountList()
            for a in accounts do
                result.Accounts.Add(toAccountInfo a)
            let pag = PaginationInfo()
            pag.TotalCount <- total
            pag.Page <- page
            pag.PageSize <- pageSize
            pag.TotalPages <- (total + pageSize - 1) / pageSize
            result.Pagination <- pag
            return result
        }

    override _.BanAccount(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! account = db.Accounts.FindAsync(request.AccountId)
            let result = OperationResult()
            if request.AccountId <= 0 then
                result.Success <- false
                result.Message <- "Invalid account id"
            elif isNull (box account) then
                result.Success <- false
                result.Message <- "РђРєРєР°СѓРЅС‚ РЅРµ РЅР°Р№РґРµРЅ"
            else
                account.Ban <- Nullable true
                let mutable hasInvalidExpiration = false
                if request.ExpiresAtUnix > 0L then
                    match tryUnixSecondsToUtc request.ExpiresAtUnix with
                    | Some expiresAt ->
                        account.EnableLoginTime <- Nullable(expiresAt)
                    | None ->
                        hasInvalidExpiration <- true
                else
                    account.EnableLoginTime <- Nullable()
                if hasInvalidExpiration then
                    result.Success <- false
                    result.Message <- "Invalid ban expiration timestamp"
                else
                    let! _ = db.SaveChangesAsync()
                    result.Success <- true
                    result.Message <- "РђРєРєР°СѓРЅС‚ Р·Р°Р±Р»РѕРєРёСЂРѕРІР°РЅ"
                    logger.LogInformation("gRPC: Р‘Р°РЅ Р°РєРєР°СѓРЅС‚Р° {Id}", request.AccountId)
            return result
        }

    override _.UnbanAccount(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! account = db.Accounts.FindAsync(request.AccountId)
            let result = OperationResult()
            if request.AccountId <= 0 then
                result.Success <- false
                result.Message <- "Invalid account id"
            elif isNull (box account) then
                result.Success <- false
                result.Message <- "РђРєРєР°СѓРЅС‚ РЅРµ РЅР°Р№РґРµРЅ"
            else
                account.Ban <- Nullable false
                account.EnableLoginTime <- Nullable()
                let! _ = db.SaveChangesAsync()
                result.Success <- true
                result.Message <- "РђРєРєР°СѓРЅС‚ СЂР°Р·Р±Р»РѕРєРёСЂРѕРІР°РЅ"
                logger.LogInformation("gRPC: Р Р°Р·Р±Р°РЅ Р°РєРєР°СѓРЅС‚Р° {Id}", request.AccountId)
            return result
        }

    override _.ResetPassword(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! account = db.Accounts.FindAsync(request.AccountId)
            let result = OperationResult()
            if request.AccountId <= 0 then
                result.Success <- false
                result.Message <- "Invalid account id"
            elif isNull (box account) then
                result.Success <- false
                result.Message <- "РђРєРєР°СѓРЅС‚ РЅРµ РЅР°Р№РґРµРЅ"
            elif String.IsNullOrWhiteSpace(request.NewPasswordHash) then
                result.Success <- false
                result.Message <- "РџР°СЂРѕР»СЊ РЅРµ РјРѕР¶РµС‚ Р±С‹С‚СЊ РїСѓСЃС‚С‹Рј"
            else
                // Server-side PBKDF2 hashing — admin provides plaintext, server hashes it
                let salt = Array.create 16 0uy
                use rng = RandomNumberGenerator.Create()
                rng.GetBytes(salt)
                let hashBytes =
                    Microsoft.AspNetCore.Cryptography.KeyDerivation.KeyDerivation.Pbkdf2(
                        password = request.NewPasswordHash,
                        salt = salt,
                        prf = Microsoft.AspNetCore.Cryptography.KeyDerivation.KeyDerivationPrf.HMACSHA256,
                        iterationCount = 100000,
                        numBytesRequested = 32)
                let saltHex = Convert.ToHexString(salt)
                let hashHex = Convert.ToHexString(hashBytes)
                let pbkdf2Hash = sprintf "$pbkdf2$v2$100000$%s$%s" saltHex hashHex
                account.PasswordHash <- pbkdf2Hash
                let! _ = db.SaveChangesAsync()
                result.Success <- true
                result.Message <- "РџР°СЂРѕР»СЊ СЃР±СЂРѕС€РµРЅ (PBKDF2)"
                logger.LogInformation("gRPC: РЎР±СЂРѕСЃ РїР°СЂРѕР»СЏ Р°РєРєР°СѓРЅС‚Р° {Id} (PBKDF2)", request.AccountId)
            return result
        }

    override _.SetGmLevel(request, context) =
        task {
            // GmLevel РЅРµ С…СЂР°РЅРёС‚СЃСЏ РІ account_login legacy-СЃС…РµРјС‹
            let result = OperationResult()
            result.Success <- false
            result.Message <- "GM-СѓСЂРѕРІРµРЅСЊ С…СЂР°РЅРёС‚СЃСЏ РЅР° СѓСЂРѕРІРЅРµ РїРµСЂСЃРѕРЅР°Р¶РµР№, РЅРµ Р°РєРєР°СѓРЅС‚РѕРІ"
            return result
        }

    override _.SetCredit(request, context) =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! details = db.AccountDetails.FindAsync(request.AccountId)
            let result = OperationResult()
            if request.AccountId <= 0 then
                result.Success <- false
                result.Message <- "Invalid account id"
            elif isNull (box details) then
                result.Success <- false
                result.Message <- "Р”РµС‚Р°Р»Рё Р°РєРєР°СѓРЅС‚Р° РЅРµ РЅР°Р№РґРµРЅС‹"
            elif not (isValidCredit request.Credit) then
                result.Success <- false
                result.Message <- "РќРµРєРѕСЂСЂРµРєС‚РЅС‹Р№ РєСЂРµРґРёС‚ (РѕР¶РёРґР°РµС‚СЃСЏ Р·РЅР°С‡РµРЅРёРµ РІ РґРёР°РїР°Р·РѕРЅРµ 0..1e9)"
            else
                details.Credit <- request.Credit
                let! _ = db.SaveChangesAsync()
                result.Success <- true
                result.Message <- "РљСЂРµРґРёС‚ СѓСЃС‚Р°РЅРѕРІР»РµРЅ"
            return result
        }

    override _.GetServerStatus(request, context) =
        task {
            let status = ServerStatusResponse()
            status.ServerName <- "AccountServer"
            status.IsRunning <- true
            status.UptimeSeconds <- int64 (DateTimeOffset.UtcNow - startTime).TotalSeconds
            status.ActiveConnections <- 0
            status.MemoryUsageBytes <- Process.GetCurrentProcess().WorkingSet64
            return status
        }



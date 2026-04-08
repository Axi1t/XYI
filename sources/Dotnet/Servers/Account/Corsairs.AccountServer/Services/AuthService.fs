namespace Corsairs.AccountServer.Services

open System
open System.Linq
open System.Security.Cryptography
open System.Text
open System.Threading.Tasks
open Microsoft.EntityFrameworkCore
open Microsoft.Extensions.DependencyInjection
open Microsoft.Extensions.Logging
open Microsoft.AspNetCore.Cryptography.KeyDerivation
open Corsairs.Platform.Database
open Corsairs.Platform.Database.Entities

/// Результат аутентификации.
/// Коды совпадают с C++ AccountServer:
///   0 = error, 1 = success, 2 = banned, 3 = bad password,
///   4 = not found, 5 = already online, 6 = saving, 7 = disabled
[<Struct>]
type AuthResult =
    | AuthSuccess of accountId: int
    | AuthBanned of reason: string
    | AuthInvalidCredentials
    | AuthAccountNotFound
    | AuthAlreadyOnline of onlineAccountId: int * loginStatus: int
    | AuthSaving of savingAccountId: int
    | AuthDisabled
    | AuthError of error: string

/// Сервис аутентификации.
/// Использует IServiceScopeFactory вместо прямого DbContext (singleton-safe).
type AuthService(scopeFactory: IServiceScopeFactory, logger: ILogger<AuthService>) =

    static member private IsValidUsername(username: string) =
        not (String.IsNullOrWhiteSpace(username)) && username.Length <= 50

    static member private IsValidLegacyPasswordInput(password: string) =
        not (String.IsNullOrEmpty(password)) && password.Length <= 255

    static member private NormalizeUsername(username: string) =
        if String.IsNullOrWhiteSpace(username) then
            ""
        else
            username.Trim()

    static member private TrimToMaxLength(maxLength: int, value: string) =
        if String.IsNullOrWhiteSpace(value) then
            ""
        else
            let trimmed = value.Trim()
            if trimmed.Length <= maxLength then trimmed
            else trimmed.Substring(0, maxLength)

    /// Password hashing module using PBKDF2 (HMAC-SHA256, 100k iterations).
    /// Format: $pbkdf2$v2$<iterations>$<salt_hex>$<hash_hex>
    /// Legacy: plaintext strings (no $pbkdf2$ prefix)
    static member private HashPassword(password: string) : string =
        let salt = Array.create 16 0uy
        use rng = RandomNumberGenerator.Create()
        rng.GetBytes(salt)
        let hash =
            KeyDerivation.Pbkdf2(
                password = password,
                salt = salt,
                prf = KeyDerivationPrf.HMACSHA256,
                iterationCount = 100000,
                numBytesRequested = 32)
        let saltHex = Convert.ToHexString(salt)
        let hashHex = Convert.ToHexString(hash)
        sprintf "$pbkdf2$v2$100000$%s$%s" saltHex hashHex

    static member private CryptographicTimingFixedEquals(a: byte[], b: byte[]) : bool =
        if a.Length <> b.Length then false
        else
            let mutable result = 0
            for i = 0 to a.Length - 1 do
                result <- result ||| int a.[i] ^^^ int b.[i]
            result = 0

    static member private VerifyPasswordHash(password: string, storedHash: string) : bool =
        if String.IsNullOrEmpty(storedHash) || not (storedHash.StartsWith("$pbkdf2$v2$")) then
            false
        else
            let parts = storedHash.Split('$')
            if parts.Length <> 6 || parts.[1] <> "pbkdf2" || parts.[2] <> "v2" then
                false
            else
                match Int32.TryParse(parts.[3]) with
                | false, _ -> false
                | true, iterations ->
                    try
                        let salt = Convert.FromHexString(parts.[4])
                        let expectedHash = Convert.FromHexString(parts.[5])
                        let actualHash =
                            KeyDerivation.Pbkdf2(
                                password = password,
                                salt = salt,
                                prf = KeyDerivationPrf.HMACSHA256,
                                iterationCount = iterations,
                                numBytesRequested = 32)
                        AuthService.CryptographicTimingFixedEquals(actualHash, expectedHash)
                    with _ -> false

    /// Проверить пароль с автоматической миграцией:
    /// - Если storedHash — новый формат ($pbkdf2$), проверяем через PBKDF2
    /// - Если storedHash — legacy plaintext, проверяем plaintext + rehash
    /// Возвращает: (isValid, needsRehash)
    static member VerifyPassword(password: string, storedHash: string) : bool * bool =
        if String.IsNullOrEmpty(storedHash) then
            (false, false)
        elif storedHash.StartsWith("$pbkdf2$v2$") then
            // New format — verify via PBKDF2
            (AuthService.VerifyPasswordHash(password, storedHash), false)
        else
            // Legacy plaintext — verify plaintext
            if String.Equals(password, storedHash, StringComparison.Ordinal) then
                (true, true)  // valid, needs rehash
            else
                (false, false)

    /// Проверить пароль (legacy-only, deprecated — используется только для обратной совместимости).
    /// Legacy-схема хранит password + salt в varchar(255).
    static member VerifyPasswordLegacy(password: string, storedPassword: string, _salt: string option) =
        let isValid, _ = AuthService.VerifyPassword(password, storedPassword)
        isValid

    /// Только проверка учётных данных (не меняет login_status).
    /// C++: AuthThread::QueryAccount() + начало AccountLogin().
    member _.ValidateLogin(username: string, password: string) : Task<AuthResult> =
        task {
            let normalizedUsername = AuthService.NormalizeUsername(username)
            if not (AuthService.IsValidUsername(normalizedUsername))
                || not (AuthService.IsValidLegacyPasswordInput(password)) then
                return AuthInvalidCredentials
            else
                try
                    use scope = scopeFactory.CreateScope()
                    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                    let! account = db.Accounts.FirstOrDefaultAsync(fun a -> a.Username = normalizedUsername)
                    if isNull (box account) then
                        return AuthAccountNotFound
                    elif account.Ban.GetValueOrDefault(false) then
                        // Проверяем enable_login_time: если в будущем — бан активен
                        if account.EnableLoginTime.HasValue && account.EnableLoginTime.Value > DateTime.UtcNow then
                            let reason = "Заблокирован до " + account.EnableLoginTime.Value.ToString("yyyy-MM-dd HH:mm")
                            return AuthBanned(reason)
                        elif account.EnableLoginTime.HasValue then
                            // Бан истёк — снимаем только после успешной проверки пароля
                            let isValid, needsRehash = AuthService.VerifyPassword(password, account.PasswordHash)
                            if not isValid then
                                return AuthInvalidCredentials
                            else
                                account.Ban <- Nullable false
                                if needsRehash then
                                    account.PasswordHash <- AuthService.HashPassword(password)
                                let! _ = db.SaveChangesAsync()
                                return AuthSuccess(account.Id)
                        else
                            return AuthBanned("Заблокирован навсегда")
                    else
                        let isValid, needsRehash = AuthService.VerifyPassword(password, account.PasswordHash)
                        if not isValid then
                            return AuthInvalidCredentials
                        else
                            // Auto-rehash legacy plaintext passwords on successful login
                            if needsRehash then
                                account.PasswordHash <- AuthService.HashPassword(password)
                                let! _ = db.SaveChangesAsync()
                                ()
                            // Проверяем login_status но НЕ меняем его
                            // C++: ACCOUNT_ONLINE=1, ACCOUNT_SAVING=2
                            match account.LoginStatus with
                            | 0 -> return AuthSuccess(account.Id)
                            | 2 -> return AuthSaving(account.Id)
                            | status -> return AuthAlreadyOnline(account.Id, status)
                with ex ->
                    logger.LogError(ex, "Ошибка аутентификации {Username}", normalizedUsername)
                    return AuthError(ex.Message)
        }

    /// Установить аккаунт в статус ONLINE.
    /// C++: UPDATE account_login SET login_status=1, login_group='...', enable_login_time=getdate(), last_login_time=getdate(), last_login_mac=..., last_login_ip=...
    member _.SetOnline(accountId: int, loginGroup: string, clientIp: string) : Task<bool> =
        task {
            if accountId <= 0 then
                return false
            else
                let normalizedLoginGroup = AuthService.TrimToMaxLength(50, loginGroup)
                let normalizedClientIp = AuthService.TrimToMaxLength(50, clientIp)

                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FindAsync(accountId)
                if isNull (box account) then return false
                else
                    account.LoginStatus <- 1
                    account.LoginGroup <- normalizedLoginGroup
                    account.LastLoginTime <- Nullable DateTime.UtcNow
                    account.LastLoginIp <- normalizedClientIp
                    account.EnableLoginTime <- Nullable DateTime.UtcNow
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("Вход: ID:{Id} на {Group}", accountId, normalizedLoginGroup)
                    return true
        }

    /// Установить аккаунт в статус SAVING.
    /// C++: UPDATE account_login SET login_status=2, enable_login_time=dateadd(s, 15, getdate())
    member _.SetSaving(accountId: int) : Task<bool> =
        task {
            if accountId <= 0 then
                return false
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FindAsync(accountId)
                if isNull (box account) then return false
                else
                    account.LoginStatus <- 2
                    account.EnableLoginTime <- Nullable(DateTime.UtcNow.AddSeconds(15.0))
                    let! _ = db.SaveChangesAsync()
                    return true
        }

    /// Логаут с обновлением playtime.
    /// C++: total_live_time += datediff(second, last_login_time, getdate()), login_status=0
    member _.LogoutWithPlaytime(accountId: int) : Task<bool> =
        task {
            if accountId <= 0 then
                return false
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FindAsync(accountId)
                if isNull (box account) then return false
                else
                    // Подсчёт времени сессии
                    if account.LastLoginTime.HasValue then
                        let sessionSeconds = int64 (DateTime.UtcNow - account.LastLoginTime.Value).TotalSeconds
                        if sessionSeconds > 0L then
                            account.TotalLiveTime <- account.TotalLiveTime + sessionSeconds

                    account.LoginStatus <- 0
                    account.LoginGroup <- null
                    account.LastLogoutTime <- Nullable DateTime.UtcNow
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("Выход: ID:{Id}", accountId)
                    return true
        }

    /// Сменить пароль.
    /// C++: UPDATE account_login SET password='newpass' WHERE name='username'
    member _.ChangePassword(username: string, newPassword: string) : Task<bool> =
        task {
            let normalizedUsername = AuthService.NormalizeUsername(username)
            if not (AuthService.IsValidUsername(normalizedUsername))
                || not (AuthService.IsValidLegacyPasswordInput(newPassword)) then
                return false
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FirstOrDefaultAsync(fun a -> a.Username = normalizedUsername)
                if isNull (box account) then return false
                else
                    account.PasswordHash <- AuthService.HashPassword(newPassword)
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("Пароль изменён: {Username}", normalizedUsername)
                    return true
        }

    /// Заблокировать/разблокировать аккаунт по ID.
    member _.DisableAccount(accountId: int, disabled: bool) : Task<bool> =
        task {
            if accountId <= 0 then
                return false
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FindAsync(accountId)
                if isNull (box account) then return false
                else
                    account.Ban <- Nullable disabled
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("{Action}: ID:{Id}", (if disabled then "Бан" else "Разбан"), accountId)
                    return true
        }

    /// Заблокировать/разблокировать аккаунт по имени.
    /// C++: OperAccountBan — UPDATE account_login SET ban=iban WHERE name='actname'
    member _.DisableAccountByName(username: string, disabled: bool) : Task<bool> =
        task {
            let normalizedUsername = AuthService.NormalizeUsername(username)
            if not (AuthService.IsValidUsername(normalizedUsername)) then
                return false
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! account = db.Accounts.FirstOrDefaultAsync(fun a -> a.Username = normalizedUsername)
                if isNull (box account) then return false
                else
                    account.Ban <- Nullable disabled
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("{Action}: {Username}", (if disabled then "Бан" else "Разбан"), normalizedUsername)
                    return true
        }

    /// Записать лог входа.
    /// C++: INSERT INTO user_log (user_id, user_name, login_time, login_ip) VALUES (...)
    member _.CreateLoginLog(accountId: int, username: string, ipAddress: string) : Task =
        task {
            if accountId <= 0 then
                ()
            else
                let normalizedUsername = AuthService.TrimToMaxLength(50, username)
                let normalizedIpAddress = AuthService.TrimToMaxLength(20, ipAddress)
                if String.IsNullOrEmpty(normalizedUsername) then
                    ()
                else
                    use scope = scopeFactory.CreateScope()
                    let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                    let log = LoginLog(
                        AccountId = accountId,
                        UserName = normalizedUsername,
                        LoginTime = Nullable DateTime.UtcNow,
                        LoginIp = normalizedIpAddress)
                    db.LoginLogs.Add(log) |> ignore
                    let! _ = db.SaveChangesAsync()
                    ()
        } :> Task

    /// Сбросить все online-статусы при старте.
    /// C++: при старте AccountServer сбрасывает все login_status != 0.
    member _.ResetAllOnline() : Task<int> =
        task {
            use scope = scopeFactory.CreateScope()
            let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
            let! count = db.Accounts.Where(fun a -> a.LoginStatus <> 0).ExecuteUpdateAsync(fun s ->
                s.SetProperty((fun a -> a.LoginStatus), 0)
                 .SetProperty((fun (a: Account) -> a.LoginGroup), (null: string)))
            if count > 0 then
                logger.LogInformation("Сброшено {Count} online-статусов при старте", count)
            return count
        }

    /// Создать новый аккаунт.
    /// C++: InsertUser — INSERT INTO account_login(name, password, sid, total_live_time, email) VALUES(...)
    member _.Register(username: string, password: string) : Task<Result<int, string>> =
        task {
            let normalizedUsername = AuthService.NormalizeUsername(username)
            if not (AuthService.IsValidUsername(normalizedUsername)) then
                return Error "Некорректное имя пользователя"
            elif not (AuthService.IsValidLegacyPasswordInput(password)) then
                return Error "Некорректный пароль"
            else
                use scope = scopeFactory.CreateScope()
                let db = scope.ServiceProvider.GetRequiredService<AccountDbContext>()
                let! exists = db.Accounts.AnyAsync(fun a -> a.Username = normalizedUsername)
                if exists then
                    return Error "Имя пользователя уже занято"
                else
                    let account = Account(
                        Username = normalizedUsername,
                        PasswordHash = AuthService.HashPassword(password))
                    db.Accounts.Add(account) |> ignore
                    let! _ = db.SaveChangesAsync()
                    logger.LogInformation("Регистрация: {Username} (ID:{Id})", normalizedUsername, account.Id)
                    return Ok account.Id
        }

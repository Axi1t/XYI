using Corsairs.AccountServer.Grpc;
using Corsairs.AccountServer.Services;
using Corsairs.Platform.Database;
using Corsairs.Platform.Grpc.Contracts.Account;
using Grpc.Core;
using Microsoft.EntityFrameworkCore;
using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Logging;

static void AssertCondition(bool condition, string message)
{
    if (!condition)
    {
        throw new InvalidOperationException(message);
    }
}

var connString = Environment.GetEnvironmentVariable("AUD002_MYSQL_CONN");
var connVarName = "AUD002_MYSQL_CONN";
if (string.IsNullOrWhiteSpace(connString))
{
    connString = Environment.GetEnvironmentVariable("AUD023_MYSQL_CONN");
    connVarName = "AUD023_MYSQL_CONN";
}

if (string.IsNullOrWhiteSpace(connString))
{
    Console.Error.WriteLine("Neither AUD002_MYSQL_CONN nor AUD023_MYSQL_CONN is set.");
    return 2;
}

var services = new ServiceCollection();
services.AddLogging(cfg =>
{
    cfg.AddSimpleConsole(options =>
    {
        options.SingleLine = true;
        options.TimestampFormat = "HH:mm:ss ";
    });
    cfg.SetMinimumLevel(LogLevel.Information);
});
services.AddAccountDatabase(DatabaseProviderType.MySql, connString);
services.AddSingleton<AuthService>();
services.AddSingleton<AccountGrpcService>();

await using var provider = services.BuildServiceProvider();

await using (var scope = provider.CreateAsyncScope())
{
    var db = scope.ServiceProvider.GetRequiredService<AccountDbContext>();
    await db.Database.EnsureDeletedAsync();
    await db.Database.EnsureCreatedAsync();
}

var auth = provider.GetRequiredService<AuthService>();
var grpc = provider.GetRequiredService<AccountGrpcService>();

Console.WriteLine($"Using connection from {connVarName}");

var username = "aud002_smoke_user";
var password = "aud002_smoke_password";
var changedPassword = "aud002_changed_password";
var loginIp = "127.0.0.1";

var registerResult = await auth.Register(username, password);
Console.WriteLine($"RegisterResultType={registerResult.GetType().FullName}");

int accountId;
string passwordHashAfterRegister;
await using (var scope = provider.CreateAsyncScope())
{
    var db = scope.ServiceProvider.GetRequiredService<AccountDbContext>();
    var account = await db.Accounts.FirstOrDefaultAsync(a => a.Username == username);
    AssertCondition(account is not null, "Registered account not found in DB.");
    accountId = account!.Id;
    passwordHashAfterRegister = account.PasswordHash;
    // Verify PBKDF2 hash format: $pbkdf2$v2$<iterations>$<salt_hex>$<hash_hex>
    Console.WriteLine($"PasswordHashFormat={account.PasswordHash.Substring(0, Math.Min(20, account.PasswordHash.Length))}...");
    AssertCondition(account.PasswordHash.StartsWith("$pbkdf2$v2$", StringComparison.Ordinal),
        $"Password NOT hashed with PBKDF2! Format: {account.PasswordHash.Substring(0, Math.Min(30, account.PasswordHash.Length))}");
    AssertCondition(account.PasswordHash.Contains("$100000$", StringComparison.Ordinal),
        $"PBKDF2 hash missing iteration count! Format: {account.PasswordHash}");
}

var loginResult = await auth.ValidateLogin(username, password);
AssertCondition(loginResult.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) == true,
    $"Login after register failed: {loginResult}");

var changePasswordResult = await auth.ChangePassword(username, changedPassword);
AssertCondition(changePasswordResult, "ChangePassword failed.");

await using (var scope = provider.CreateAsyncScope())
{
    var db = scope.ServiceProvider.GetRequiredService<AccountDbContext>();
    var account = await db.Accounts.FirstOrDefaultAsync(a => a.Username == username);
    AssertCondition(account is not null, "Account missing after ChangePassword.");
    Console.WriteLine($"ChangedPasswordHashFormat={account!.PasswordHash.Substring(0, Math.Min(20, account.PasswordHash.Length))}...");
    AssertCondition(account.PasswordHash.StartsWith("$pbkdf2$v2$", StringComparison.Ordinal),
        $"Changed password NOT hashed with PBKDF2! Format: {account.PasswordHash}");
    AssertCondition(account.PasswordHash != passwordHashAfterRegister,
        "Password hash did not change after ChangePassword.");
}

var oldPasswordLogin = await auth.ValidateLogin(username, password);
AssertCondition(oldPasswordLogin.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) != true,
    $"Old password still authenticates after ChangePassword: {oldPasswordLogin}");

var changedPasswordLogin = await auth.ValidateLogin(username, changedPassword);
AssertCondition(changedPasswordLogin.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) == true,
    $"Login with changed password failed: {changedPasswordLogin}");

var banRequest = new BanAccountRequest
{
    AccountId = accountId,
    Reason = "AUD-023 smoke ban",
    ExpiresAtUnix = DateTimeOffset.UtcNow.AddMinutes(30).ToUnixTimeSeconds()
};
var banResult = await grpc.BanAccount(banRequest, null!);
AssertCondition(banResult.Success, $"Ban failed: {banResult.Message}");

var bannedLoginResult = await auth.ValidateLogin(username, changedPassword);
AssertCondition(bannedLoginResult.ToString()?.StartsWith("AuthBanned", StringComparison.Ordinal) == true,
    $"Expected banned login, got: {bannedLoginResult}");

var unbanResult = await grpc.UnbanAccount(new UnbanAccountRequest { AccountId = accountId }, null!);
AssertCondition(unbanResult.Success, $"Unban failed: {unbanResult.Message}");

var loginAfterUnban = await auth.ValidateLogin(username, changedPassword);
AssertCondition(loginAfterUnban.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) == true,
    $"Login after unban failed: {loginAfterUnban}");

var setOnline = await auth.SetOnline(accountId, "SmokeGroup", loginIp);
AssertCondition(setOnline, "SetOnline failed.");
var logout = await auth.LogoutWithPlaytime(accountId);
AssertCondition(logout, "LogoutWithPlaytime failed.");

// Test legacy plaintext migration
var legacyUsername = "aud002_legacy_user";
var legacyPassword = "legacy_plaintext_pass";
await using (var scope2 = provider.CreateAsyncScope())
{
    var db = scope2.ServiceProvider.GetRequiredService<AccountDbContext>();
    var legacyAccount = new Corsairs.Platform.Database.Entities.Account
    {
        Username = legacyUsername,
        PasswordHash = legacyPassword, // Store as plaintext (legacy behavior)
    };
    db.Accounts.Add(legacyAccount);
    await db.SaveChangesAsync();
}
Console.WriteLine($"Legacy account created: {legacyUsername} (plaintext password)");

var legacyLoginBefore = await auth.ValidateLogin(legacyUsername, legacyPassword);
AssertCondition(legacyLoginBefore.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) == true,
    $"Legacy login failed before migration: {legacyLoginBefore}");

await using (var scope3 = provider.CreateAsyncScope())
{
    var db = scope3.ServiceProvider.GetRequiredService<AccountDbContext>();
    var migratedAccount = await db.Accounts.FirstOrDefaultAsync(a => a.Username == legacyUsername);
    AssertCondition(migratedAccount is not null, "Migrated account not found.");
    Console.WriteLine($"Legacy password after migration: {migratedAccount!.PasswordHash.Substring(0, Math.Min(20, migratedAccount.PasswordHash.Length))}...");
    AssertCondition(migratedAccount.PasswordHash.StartsWith("$pbkdf2$v2$", StringComparison.Ordinal),
        $"Legacy password NOT migrated to PBKDF2! Still: {migratedAccount.PasswordHash}");
}

// Verify legacy password no longer works as plaintext
var legacyPlaintextLogin = await auth.ValidateLogin(legacyUsername, legacyPassword);
AssertCondition(legacyPlaintextLogin.ToString()?.StartsWith("AuthSuccess", StringComparison.Ordinal) == true,
    $"Legacy login after migration failed (should still work with same password): {legacyPlaintextLogin}");

Console.WriteLine($"AUD002_PASSWORD_LIFECYCLE_OK accountId={accountId} user={username}");
Console.WriteLine($"AUD002_MIGRATION_OK legacy={legacyUsername}");
Console.WriteLine($"AUD002_SMOKE_OK accountId={accountId} user={username} legacy={legacyUsername}");
return 0;

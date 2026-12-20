using System.Net.Http.Json;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

internal record Session(string Id, string Refresh, string? XboxRefresh);
internal record Profile(string Id, string Name);
internal record XboxProfile(ulong Xuid, string Tag, string? Picture);

internal static class Vault
{
    internal static Session? Read(string path)
    {
        byte[] cipher;
        try { cipher = File.ReadAllBytes(path); }
        catch (FileNotFoundException) { return null; }
        catch (DirectoryNotFoundException) { return null; }
        var plain = ProtectedData.Unprotect(cipher, null, DataProtectionScope.CurrentUser);
        try {
            var session = JsonSerializer.Deserialize<Session>(plain);
            if (string.IsNullOrEmpty(session?.Id) || string.IsNullOrEmpty(session.Refresh))
                throw new CryptographicException();
            return session;
        } finally { CryptographicOperations.ZeroMemory(plain); }
    }

    internal static void Save(string path, Session session)
    {
        var plain = JsonSerializer.SerializeToUtf8Bytes(session);
        byte[] cipher;
        try { cipher = ProtectedData.Protect(plain, null, DataProtectionScope.CurrentUser); }
        finally { CryptographicOperations.ZeroMemory(plain); }
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        string next = path + ".new";
        try {
            File.WriteAllBytes(next, cipher);
            File.Move(next, path, true);
        } finally { File.Delete(next); }
    }

    internal static void Forget(string path)
    {
        try { File.Delete(path + ".new"); File.Delete(path); }
        catch (DirectoryNotFoundException) { }
    }
}

internal static class Broker
{
    static string Required(this JsonElement json, string key) =>
        json.TryGetProperty(key, out var item) && item.GetString() is { Length: > 0 } text
            ? text : throw new AccountError("Incomplete account response. Please sign in again.");

    static string RefreshValue(JsonElement token, string? previous) =>
        token.TryGetProperty("refresh_token", out _) ? token.Required("refresh_token") :
        previous ?? throw new AccountError("No refresh grant. Allow offline access to save this session.");

    static async Task<Profile> Me(JsonElement token)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, "https://graph.microsoft.com/v1.0/me?$select=id,displayName");
        request.Headers.Authorization = new("Bearer", token.Required("access_token"));
        using var response = await OAuth.Http.SendAsync(request);
        if (!response.IsSuccessStatusCode) throw new AccountError("Microsoft profile unavailable. Check delegated User.Read consent.");
        var me = await response.Content.ReadFromJsonAsync<JsonElement>();
        return new(me.Required("id"), me.Required("displayName"));
    }

    static async Task<JsonElement> XboxRequest(string url, object body, string failure)
    {
        using var request = new HttpRequestMessage(HttpMethod.Post, url) { Content = JsonContent.Create(body,
            options: JsonSerializerOptions.Default) }; // Xbox contract uses case-sensitive property names.
        request.Headers.Add("x-xbl-contract-version", "1");
        using var response = await OAuth.Http.SendAsync(request);
        if (!response.IsSuccessStatusCode) throw new AccountError(failure);
        return await response.Content.ReadFromJsonAsync<JsonElement>();
    }

    internal static XboxProfile ParseProfile(JsonElement json)
    {
        var users = json.GetProperty("profileUsers");
        if (users.GetArrayLength() != 1 || !ulong.TryParse(users[0].Required("id"), out ulong id) || id == 0)
            throw new AccountError("Xbox did not return a unique profile.");
        string? tag = null, picture = null;
        foreach (var item in users[0].GetProperty("settings").EnumerateArray()) {
            switch (item.Required("id")) {
                case "Gamertag": tag = item.Required("value"); break;
                case "GameDisplayPicRaw":
                    if (item.TryGetProperty("value", out var value) && Uri.TryCreate(value.GetString(), UriKind.Absolute, out var uri)
                        && uri.Scheme == "https" && uri.IsDefaultPort && uri.UserInfo == "" && uri.Host.EndsWith(".xboxlive.com", StringComparison.OrdinalIgnoreCase))
                        picture = uri.AbsoluteUri;
                    break;
            }
        }
        return new(id, tag ?? throw new AccountError("Xbox gamertag unavailable."), picture);
    }

    static async Task<XboxProfile> XboxMe(JsonElement token)
    {
        var user = await XboxRequest("https://user.auth.xboxlive.com/user/authenticate", new {
            RelyingParty = "http://auth.xboxlive.com", TokenType = "JWT",
            Properties = new { AuthMethod = "RPS", SiteName = "user.auth.xboxlive.com", RpsTicket = "d=" + token.Required("access_token") }
        }, "Xbox user authorization denied for this application.");
        var service = await XboxRequest("https://xsts.auth.xboxlive.com/xsts/authorize", new {
            RelyingParty = "http://xboxlive.com", TokenType = "JWT",
            Properties = new { SandboxId = "RETAIL", UserTokens = new[] { user.Required("Token") } }
        }, "Xbox services did not authorize this application or account.");
        string hash = service.GetProperty("DisplayClaims").GetProperty("xui")[0].Required("uhs");
        using var request = new HttpRequestMessage(HttpMethod.Get,
            "https://profile.xboxlive.com/users/me/profile/settings?settings=Gamertag,GameDisplayPicRaw");
        request.Headers.Add("x-xbl-contract-version", "2");
        request.Headers.Add("Authorization", "XBL3.0 x=" + hash + ";" + service.Required("Token"));
        using var response = await OAuth.Http.SendAsync(request);
        if (!response.IsSuccessStatusCode) throw new AccountError("Xbox profile access denied or unavailable.");
        return ParseProfile(await response.Content.ReadFromJsonAsync<JsonElement>());
    }

    // Hand the webview only a bounded inline image, never a remote URL, token or clickable scheme.
    static async Task<string> Gamerpic(string url)
    {
        using var response = await OAuth.Http.GetAsync(url);
        if (!response.IsSuccessStatusCode) return "";
        string? type = response.Content.Headers.ContentType?.MediaType;
        if (type is not ("image/jpeg" or "image/png")) return "";
        return $"data:{type};base64," + Convert.ToBase64String(await response.Content.ReadAsByteArrayAsync());
    }

    static readonly CancellationTokenSource Cancel = new();
    static string Picture = "";

    // One active account. Switching replaces it only after Microsoft has verified the new identity.
    // Never combine Microsoft Graph and Xbox scopes, or associate accounts based on display names.
    static async Task Run(string action, string path)
    {
        if (action == "signout") { Vault.Forget(path); return; }
        bool login = action == "signin";
        Session? old = login ? null : Vault.Read(path);
        if (!login && old == null) {
            if (action != "restore") throw new AccountError("Sign in with Microsoft first.");
            return;
        }
        var token = login ? await OAuth.SignIn(OAuth.Microsoft, Cancel.Token) : await OAuth.Refresh(old!.Refresh, OAuth.Microsoft);
        var profile = await Me(token);
        if (old != null && old.Id != profile.Id) throw new AccountError("Microsoft account changed. Sign in again.");
        var session = new Session(profile.Id, RefreshValue(token, old?.Refresh), old?.XboxRefresh);
        Cancel.Token.ThrowIfCancellationRequested();
        if (session != old) Vault.Save(path, session);
        Name = profile.Name;
        if (action != "xbox" && session.XboxRefresh == null) return;
        try {
            var xbox = action == "xbox" ? await OAuth.SignIn(OAuth.Xbox, Cancel.Token) : await OAuth.Refresh(session.XboxRefresh!, OAuth.Xbox);
            string refresh = RefreshValue(xbox, action == "xbox" ? null : session.XboxRefresh);
            if (action == "xbox") {
                // Prove the second picker selected the same user using the pre-consented Graph resource.
                var check = await Me(await OAuth.Refresh(refresh, OAuth.Microsoft));
                if (check.Id != profile.Id) throw new AccountError("Different account selected. Choose the same Microsoft account for Xbox.");
            }
            var identity = await XboxMe(xbox);
            Cancel.Token.ThrowIfCancellationRequested();
            if (refresh != session.XboxRefresh) Vault.Save(path, session with { XboxRefresh = refresh });
            Xbox = identity;
            if (identity.Picture != null) Picture = await Gamerpic(identity.Picture);
        } catch (AccountError ex) { Error = "Xbox: " + ex.Message; }
    }

    static string Name = "", Error = "";
    static XboxProfile? Xbox;
    static string Field(string value) => new(value.Take(160).Select(c => char.IsControl(c) ? ' ' : c).ToArray());

    public static async Task<int> Main(string[] args)
    {
        if (args is not ["restore" or "signin" or "signout" or "xbox"]) return 2;
        if (args[0] is "signin" or "xbox" && Console.IsInputRedirected) {
            // A newline means Cancel. EOF means the launcher exited during interactive consent.
            new Thread(() => {
                try { Console.ReadLine(); }
                catch (IOException) { }
                Cancel.Cancel();
            }) { IsBackground = true }.Start();
        }
        try {
            string dir = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData, Environment.SpecialFolderOption.DoNotVerify);
            if (!Path.IsPathFullyQualified(dir)) throw new IOException();
            string path = Path.Combine(dir, "sludgemu", "accounts", "session.dpapi");
            // Serialize changes across instances; never restore over a concurrent sign-out.
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            using var guard = new FileStream(path + ".lock", FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None, 1, FileOptions.DeleteOnClose);
            await Run(args[0], path);
        } catch (AccountError ex) { Error = ex.Message; }
          catch (OperationCanceledException) { Error = Cancel.IsCancellationRequested ? "Sign-in canceled." : "Sign-in or network request timed out."; }
          catch (HttpRequestException) { Error = "Cannot reach the account service. Check your connection."; }
          catch (CryptographicException) { Error = "Cannot unlock this Windows session. Sign out to clear it."; }
          catch (IOException) { Error = "Account storage is busy or unavailable."; }
          catch (UnauthorizedAccessException) { Error = "Access denied to account storage."; }
          catch (System.ComponentModel.Win32Exception) { Error = "Cannot start the browser or local callback."; }
          catch (Exception ex) when (ex is JsonException or InvalidOperationException or KeyNotFoundException or IndexOutOfRangeException or FormatException or ArgumentException) {
              Error = "Unexpected account service response.";
          }
        // Bounded UTF-8 fields on a private pipe. No token, response body, address or exception details.
        Console.OutputEncoding = new UTF8Encoding(false);
        Console.Write(JsonSerializer.Serialize(new {
            name = Field(Name), tag = Field(Xbox?.Tag ?? ""), xuid = Xbox?.Xuid.ToString() ?? "",
            picture = Picture, error = Field(Error)
        }));
        return Error.Length == 0 ? 0 : 1;
    }
}

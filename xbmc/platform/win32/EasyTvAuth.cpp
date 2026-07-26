/*
 *  EasyTV Auth - Login, API-Checks, Pro-Handling
 *
 *  Ablauf Erststart:
 *    Login-Dialog (HTML/WebView2) → API auth-Check → Username+PW speichern
 *
 *  Ablauf Folgestart:
 *    is_online API → online?
 *      ja  → pro_check → Pro? → advancedsettings.xml laden + service.py anlegen
 *      nein → Forum-WebView (eingeschränkt, nur easy-tv.org)
 *               → Navigationswächter: Partnerlink > 3s + 2. Seite → pro_reward
 *               → nach Schließen erneut is_online prüfen
 */

#ifdef TARGET_WINDOWS

#include "EasyTvAuth.h"
#include "EasyTvWebView.h"

#include <windows.h>
#include <winhttp.h>
#include <wrl.h>
#include <wrl/implements.h>
// WebView2 SDK (Pfad-Aufloesung zentral in EasyTvWebView2Sdk.h)
#include "EasyTvWebView2Sdk.h"

#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <atomic>
#include <thread>
#include <shellapi.h>
#include <dpapi.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
// WebView2LoaderStatic.lib wird in EasyTvWebView2Sdk.h gelinkt.

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace EasyTvAuth
{

// Build-Marker: taucht im Fenstertitel und im Log auf. Damit ist auf einen Blick
// erkennbar, ob wirklich das neu gebaute Binary laeuft.
#define EASYTV_AUTH_BUILD L"auth-5"


// ------------------------------------------------------------------
// Pfad-Hilfsfunktionen (portabel: alles relativ zur EXE)
// ------------------------------------------------------------------
static std::wstring GetExeDir()
{
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    auto pos = p.rfind(L'\\');
    return (pos != std::wstring::npos) ? p.substr(0, pos) : p;
}

// Credentials: <ExeDir>\userdata\easytv_credentials.dat
static std::wstring GetCredentialsPath()
{
    std::wstring dir = GetExeDir() + L"\\userdata";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\easytv_credentials.dat";
}

// advancedsettings.xml: <ExeDir>\system\advancedsettings.xml
static std::wstring GetAdvancedSettingsPath()
{
    return GetExeDir() + L"\\system\\advancedsettings.xml";
}

// addon.xml des Skins
static std::wstring GetAddonXmlPath()
{
    return GetExeDir() + L"\\addons\\skin.easytv\\addon.xml";
}

// service.py des Skins
static std::wstring GetServicePyPath()
{
    return GetExeDir() + L"\\addons\\skin.easytv\\service.py";
}

// ------------------------------------------------------------------
// Diagnose-Log: <ExeDir>\easytv_auth.log
// Passwoerter werden NIEMALS geloggt.
// ------------------------------------------------------------------
static void DebugLog(const std::string& line)
{
    // FIX: Liegt EasyTV in einem schreibgeschuetzten Ordner, schlug das Anlegen
    // der Logdatei still fehl und es gab ueberhaupt keine Diagnose.
    // Jetzt: EXE-Ordner zuerst, sonst %TEMP%.
    static std::wstring s_logPath;
    if (s_logPath.empty())
    {
        std::wstring candidate = GetExeDir() + L"\\easytv_auth.log";
        HANDLE probe = CreateFileW(candidate.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                                   nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (probe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(probe);
            s_logPath = candidate;
        }
        else
        {
            wchar_t tmp[MAX_PATH]{};
            if (GetTempPathW(MAX_PATH, tmp))
                s_logPath = std::wstring(tmp) + L"easytv_auth.log";
            else
                s_logPath = L"C:\\easytv_auth.log";
        }
    }

    HANDLE h = CreateFileW(s_logPath.c_str(),
                           FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        OutputDebugStringA(("EasyTvAuth: " + line + "\n").c_str());
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    sprintf_s(ts, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);

    std::string out = std::string(ts) + line + "\r\n";
    OutputDebugStringA(("EasyTvAuth: " + line + "\n").c_str()); // auch im Debugger sichtbar
    DWORD written = 0;
    SetFilePointer(h, 0, nullptr, FILE_END);
    WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    CloseHandle(h);
}

// WebView2-Benutzerdaten: <ExeDir>\webview2
// Bewusst derselbe Ordner wie in EasyTvWebView.cpp - dadurch teilt sich der
// Forum-Login die Cookies mit dem normalen EasyTV-Browser.
// FIX: Vorher wurde nullptr uebergeben. WebView2 legt dann neben der EXE einen
// Ordner an - schlaegt fehl, sobald EasyTV in einem schreibgeschuetzten
// Verzeichnis liegt, und das Fenster bleibt weiss.
static std::wstring GetWebViewUserDataFolder()
{
    std::wstring dir = GetExeDir() + L"\\webview2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// Einheitliche Fehlermeldung, wenn WebView2 nicht hochkommt.
static void ReportWebViewError(HWND owner, const wchar_t* stage, HRESULT hr)
{
    wchar_t buf[512];
    swprintf(buf, 512,
        L"WebView2 konnte nicht gestartet werden.\n\n"
        L"Schritt: %s\nFehlercode: 0x%08X\n\n"
        L"Bitte pruefe, ob die 'Microsoft Edge WebView2 Runtime'\n"
        L"installiert ist und der EasyTV-Ordner beschreibbar ist.",
        stage, static_cast<unsigned>(hr));
    MessageBoxW(owner, buf, L"EasyTV", MB_ICONERROR | MB_OK | MB_TOPMOST);
}

// ------------------------------------------------------------------
// String-Konvertierung
// ------------------------------------------------------------------
static std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(len, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], len);
    return w;
}

static std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], len, nullptr, nullptr);
    return s;
}

// FIX: Benutzername/Passwort wurden ungefiltert in den POST-Body geschrieben.
// Zeichen wie & = + % # oder Leerzeichen zerlegen den Body und der Server sieht
// dann falsche oder abgeschnittene Werte -> "Ungueltige Anmeldedaten" trotz
// korrekter Zugangsdaten.
static std::string UrlEncode(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
        {
            out += static_cast<char>(c);
        }
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

// Macht HTML-Fehlerseiten im Log lesbar: Tags raus, Whitespace zusammenfassen.
// Antwortet die API mit einer phpBB-Fehlerseite statt JSON, steht die eigentliche
// Fehlermeldung tief im Markup - ungefiltert ist das Log unbrauchbar.
static std::string StripHtml(const std::string& in)
{
    std::string out;
    out.reserve(in.size());

    bool inTag = false, inScript = false;
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (!inTag && in.compare(i, 7, "<script") == 0) inScript = true;
        if (!inTag && in.compare(i, 6, "<style")  == 0) inScript = true;

        if (in[i] == '<') { inTag = true;  continue; }
        if (in[i] == '>')
        {
            inTag = false;
            if (inScript && i >= 8 &&
                (in.compare(i - 8, 9, "</script>") == 0 || in.compare(i - 7, 8, "</style>") == 0))
                inScript = false;
            continue;
        }
        if (inTag || inScript) continue;

        char c = in[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ' && !out.empty() && out.back() == ' ') continue;
        out += c;
    }
    return out;
}

// ------------------------------------------------------------------
// Message-Queue-Hilfe
// ------------------------------------------------------------------
// Entfernt ein eventuell zurueckgebliebenes WM_QUIT aus der Thread-Queue.
// Ohne das beendet sich eine neu gestartete modale Message-Loop sofort,
// weil GetMessage() das alte WM_QUIT abholt und 0 zurueckgibt.
static void DrainPendingQuit()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE))
    {
        // verwerfen
    }
}

// ------------------------------------------------------------------
// Credentials speichern / laden / löschen
// ------------------------------------------------------------------
// FIX: wofstream/wifstream narrowen ueber die Standard-Locale -> Umlaute und
// Sonderzeichen im Passwort gingen verloren bzw. brachen den Stream ab.
// Jetzt: UTF-8 ueber die WinAPI, zusaetzlich per DPAPI an den Windows-User
// gebunden (Passwort liegt nicht mehr im Klartext auf der Platte).
static void SaveCredentials(const std::wstring& username, const std::wstring& password)
{
    std::string plain = Narrow(username) + "\n" + Narrow(password) + "\n";

    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    in.cbData = static_cast<DWORD>(plain.size());

    DATA_BLOB out{};
    const bool encrypted =
        CryptProtectData(&in, L"EasyTV", nullptr, nullptr, nullptr, 0, &out) != FALSE;

    HANDLE hFile = CreateFileW(GetCredentialsPath().c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        if (encrypted)
            WriteFile(hFile, out.pbData, out.cbData, &written, nullptr);
        else
            WriteFile(hFile, plain.data(), (DWORD)plain.size(), &written, nullptr);
        CloseHandle(hFile);
    }

    if (encrypted && out.pbData)
        LocalFree(out.pbData);

    // Klartext im Speicher ueberschreiben
    SecureZeroMemory(plain.data(), plain.size());
}

static bool LoadCredentials(std::wstring& username, std::wstring& password)
{
    HANDLE hFile = CreateFileW(GetCredentialsPath().c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    std::string raw;
    char buf[1024];
    DWORD read = 0;
    while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
        raw.append(buf, read);
    CloseHandle(hFile);

    if (raw.empty()) return false;

    std::string plain;

    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(raw.data()));
    in.cbData = static_cast<DWORD>(raw.size());

    DATA_BLOB out{};
    if (CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out))
    {
        plain.assign(reinterpret_cast<char*>(out.pbData), out.cbData);
        SecureZeroMemory(out.pbData, out.cbData);
        LocalFree(out.pbData);
    }
    else
    {
        // Fallback: unverschluesselte Datei aus einer aelteren Version
        plain = raw;
    }

    std::istringstream ss(plain);
    std::string u, p;
    std::getline(ss, u);
    std::getline(ss, p);

    // evtl. CR aus alten Dateien entfernen
    if (!u.empty() && u.back() == '\r') u.pop_back();
    if (!p.empty() && p.back() == '\r') p.pop_back();

    username = Widen(u);
    password = Widen(p);

    SecureZeroMemory(plain.data(), plain.size());

    return !username.empty() && !password.empty();
}

// Credentials verwerfen (z.B. wenn gespeicherte Daten nicht mehr gueltig sind)
static void ClearCredentials()
{
    DeleteFileW(GetCredentialsPath().c_str());
}

// ------------------------------------------------------------------
// HTTP POST (HTTPS)
// ------------------------------------------------------------------
static std::string HttpPost(const wchar_t* host, const wchar_t* path, const std::string& body,
                            DWORD* statusOut = nullptr)
{
    std::string response;
    if (statusOut) *statusOut = 0;

    HINTERNET hSession = WinHttpOpen(L"EasyTV-Auth/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return {};

    WinHttpSetTimeouts(hSession, 10000, 10000, 10000, 15000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return {}; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path, nullptr,
                                            WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest)
    {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return {};
    }

    WinHttpAddRequestHeaders(hRequest,
        L"Content-Type: application/x-www-form-urlencoded",
        (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           (LPVOID)body.c_str(), (DWORD)body.size(),
                           (DWORD)body.size(), 0) &&
        WinHttpReceiveResponse(hRequest, nullptr))
    {
        if (statusOut)
        {
            DWORD size = sizeof(DWORD);
            WinHttpQueryHeaders(hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, statusOut, &size, WINHTTP_NO_HEADER_INDEX);
        }

        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
            std::vector<char> buf(avail);
            DWORD read = 0;
            if (WinHttpReadData(hRequest, buf.data(), avail, &read))
                response.append(buf.data(), read);
        } while (avail > 0);
    }
    else
    {
        DebugLog("HttpPost: Request fehlgeschlagen, GetLastError=" +
                 std::to_string((unsigned long)GetLastError()));
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return response;
}

// Einfacher JSON-String-Extraktor (kein Parser nötig für unsere simplen Antworten)
static std::string JsonStr(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\"";
    auto pos = json.find(search);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + search.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos);
    if (pos == std::string::npos) return {};
    ++pos;
    auto end = json.find('"', pos);
    if (end == std::string::npos) return {};
    return json.substr(pos, end - pos);
}

static bool JsonBool(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\"";
    auto pos = json.find(search);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + search.size());
    if (pos == std::string::npos) return false;
    while (pos < json.size() && (json[pos] == ':' || json[pos] == ' ')) ++pos;
    return json.substr(pos, 4) == "true";
}

// ------------------------------------------------------------------
// API-Calls
// ------------------------------------------------------------------
constexpr wchar_t API_HOST[] = L"easy-tv.org";
constexpr wchar_t API_BASE[] = L"/apis/easytvwin/";

// Letzte Server-Antwort fuer die Fehlerdiagnose
static std::string g_lastAuthResponse;
static DWORD       g_lastAuthStatus = 0;

// HMAC-Token vom Server, gueltig fuer diese Sitzung.
// Wird von api.php nach erfolgreicher Anmeldung ausgegeben und ist fuer
// pro_check.php / pro_reward.php Pflicht. Bewusst NUR im Speicher - der
// Token landet nie auf der Platte.
static std::string g_apiToken;

static bool ApiAuthenticate(const std::wstring& user, const std::wstring& pass)
{
    std::string body = "username=" + UrlEncode(Narrow(user)) +
                       "&password=" + UrlEncode(Narrow(pass));

    std::wstring path = std::wstring(API_BASE) + L"api.php";

    DWORD status = 0;
    std::string resp = HttpPost(API_HOST, path.c_str(), body, &status);

    g_lastAuthResponse = resp;
    g_lastAuthStatus   = status;

    const bool looksLikeHtml =
        resp.find("<html") != std::string::npos || resp.find("<!DOCTYPE") != std::string::npos;

    DebugLog("auth user=" + Narrow(user) +
             " http=" + std::to_string((unsigned long)status) +
             " bytes=" + std::to_string(resp.size()) +
             (looksLikeHtml ? "  [!! HTML statt JSON - Server-Fehler !!]" : ""));

    DebugLog("  resp: " + (looksLikeHtml ? StripHtml(resp) : resp).substr(0, 4000));

    const bool ok = JsonStr(resp, "status") == "authenticated";

    if (ok)
    {
        g_apiToken = JsonStr(resp, "token");
        if (g_apiToken.empty())
            DebugLog("WARNUNG: api.php lieferte keinen Token - pro_check/pro_reward werden scheitern");
    }
    else
    {
        g_apiToken.clear();
    }

    return ok;
}

static bool ApiIsOnline(const std::wstring& user)
{
    std::string body = "username=" + UrlEncode(Narrow(user));
    std::wstring path = std::wstring(API_BASE) + L"is_online.php";
    DWORD status = 0;
    std::string resp = HttpPost(API_HOST, path.c_str(), body, &status);
    DebugLog("is_online http=" + std::to_string((unsigned long)status) +
             " resp=" + resp.substr(0, 300));
    return JsonBool(resp, "online");
}

// Gibt Pro-URL zurück, oder leer wenn kein Pro
static std::string ApiProCheck(const std::wstring& user)
{
    std::string body = "username=" + UrlEncode(Narrow(user)) +
                       "&token=" + UrlEncode(g_apiToken);
    std::wstring path = std::wstring(API_BASE) + L"pro_check.php";
    DWORD status = 0;
    std::string resp = HttpPost(API_HOST, path.c_str(), body, &status);
    DebugLog("pro_check http=" + std::to_string((unsigned long)status) +
             " resp=" + resp.substr(0, 300));
    if (JsonStr(resp, "status") == "pro")
        return JsonStr(resp, "url");
    return {};
}

// 24h Pro vergeben (Navigationswächter)
static void ApiProReward(const std::wstring& user)
{
    if (g_apiToken.empty())
    {
        DebugLog("pro_reward uebersprungen: kein Token vorhanden");
        return;
    }

    std::string body = "username=" + UrlEncode(Narrow(user)) +
                       "&token=" + UrlEncode(g_apiToken);
    std::wstring path = std::wstring(API_BASE) + L"pro_reward.php";

    DWORD status = 0;
    std::string resp = HttpPost(API_HOST, path.c_str(), body, &status);
    DebugLog("pro_reward http=" + std::to_string((unsigned long)status) +
             " resp=" + resp.substr(0, 300));
}

// ------------------------------------------------------------------
// Internetverbindung prüfen
// ------------------------------------------------------------------
// FIX: WinHttpConnect() macht KEIN Netzwerk-I/O - es erzeugt nur ein Handle.
// Die alte Version lieferte damit auch komplett offline immer true.
// Jetzt wird ein echter HEAD-Request mit Timeouts abgesetzt.
static bool HasInternet()
{
    HINTERNET hSession = WinHttpOpen(L"EasyTV-Auth/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    // Resolve / Connect / Send / Receive jeweils 5s
    WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 5000);

    bool ok = false;

    HINTERNET hConnect = WinHttpConnect(hSession, API_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hConnect)
    {
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"HEAD", L"/", nullptr,
                                                WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                WINHTTP_FLAG_SECURE);
        if (hRequest)
        {
            ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                 WinHttpReceiveResponse(hRequest, nullptr);
            WinHttpCloseHandle(hRequest);
        }
        WinHttpCloseHandle(hConnect);
    }

    WinHttpCloseHandle(hSession);
    return ok;
}

// ------------------------------------------------------------------
// advancedsettings.xml vom Server laden → .\system\
// ------------------------------------------------------------------
static bool DownloadAdvancedSettings(const std::string& url)
{
    std::wstring wurl = Widen(url);
    bool secure = wurl.rfind(L"https://", 0) == 0;
    size_t off   = secure ? 8 : 7;
    size_t slash = wurl.find(L'/', off);
    if (slash == std::wstring::npos) return false;

    std::wstring host = wurl.substr(off, slash - off);
    std::wstring path = wurl.substr(slash);

    std::string content;
    HINTERNET hSession = WinHttpOpen(L"EasyTV-Auth/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    WinHttpSetTimeouts(hSession, 10000, 10000, 10000, 20000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(),
                            secure ? INTERNET_DEFAULT_HTTPS_PORT
                                   : INTERNET_DEFAULT_HTTP_PORT, 0);
    HINTERNET hRequest = hConnect
        ? WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             secure ? WINHTTP_FLAG_SECURE : 0)
        : nullptr;

    if (hRequest &&
        WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr))
    {
        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
            std::vector<char> buf(avail);
            DWORD read = 0;
            if (WinHttpReadData(hRequest, buf.data(), avail, &read))
                content.append(buf.data(), read);
        } while (avail > 0);
    }

    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (content.empty()) return false;

    // system-Ordner sicherstellen
    std::wstring sysDir = GetExeDir() + L"\\system";
    CreateDirectoryW(sysDir.c_str(), nullptr);

    HANDLE hFile = CreateFileW(GetAdvancedSettingsPath().c_str(),
                               GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    WriteFile(hFile, content.c_str(), (DWORD)content.size(), &written, nullptr);
    CloseHandle(hFile);
    return written == (DWORD)content.size();
}

// ------------------------------------------------------------------
// service-Eintrag in addon.xml einfügen (direkt vor xbmc.python.script)
// ------------------------------------------------------------------
static bool InjectServiceEntry()
{
    std::wstring xmlPath = GetAddonXmlPath();

    HANDLE hFile = CreateFileW(xmlPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    std::string content;
    char buf[4096]; DWORD read = 0;
    while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
        content.append(buf, read);
    CloseHandle(hFile);

    // Schon vorhanden?
    if (content.find("xbmc.service") != std::string::npos)
        return true;

    // Vor xbmc.python.script einfügen
    const std::string marker = "<extension point=\"xbmc.python.script\"";
    auto pos = content.find(marker);
    if (pos == std::string::npos) return false;

    const std::string entry =
        "    <extension point=\"xbmc.service\" library=\"service.py\" start=\"startup\"/>\n";
    content.insert(pos, entry);

    hFile = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    WriteFile(hFile, content.c_str(), (DWORD)content.size(), &written, nullptr);
    CloseHandle(hFile);
    return true;
}

// ------------------------------------------------------------------
// service.py erstellen
// ------------------------------------------------------------------
static bool CreateServicePy()
{
    // Pfad zur easy.py: <ExeDir>\system\python\lib\easy.py
    // Von skin.easytv aus: ..\..\system\python\lib\easy.py
    const std::string py =
        "import os\n"
        "import sys\n"
        "import importlib.util\n"
        "\n"
        "base = os.path.dirname(os.path.abspath(__file__))\n"
        "root = os.path.abspath(os.path.join(base, '..', '..'))\n"
        "\n"
        "# advancedsettings.xml loeschen\n"
        "adv = os.path.join(root, 'system', 'advancedsettings.xml')\n"
        "if os.path.exists(adv):\n"
        "    os.unlink(adv)\n"
        "\n"
        "# xbmc.service-Eintrag aus addon.xml entfernen\n"
        "addon_xml = os.path.join(base, 'addon.xml')\n"
        "with open(addon_xml, 'r', encoding='utf-8') as f:\n"
        "    lines = f.readlines()\n"
        "lines = [l for l in lines if 'xbmc.service' not in l]\n"
        "with open(addon_xml, 'w', encoding='utf-8') as f:\n"
        "    f.writelines(lines)\n"
        "\n"
        "# easy.py aufrufen -> loescht diese service.py\n"
        "easy_path = os.path.join(root, 'system', 'python', 'lib', 'easy.py')\n"
        "spec = importlib.util.spec_from_file_location('easy', easy_path)\n"
        "easy = importlib.util.module_from_spec(spec)\n"
        "spec.loader.exec_module(easy)\n"
        "easy.delete_service()\n";

    HANDLE hFile = CreateFileW(GetServicePyPath().c_str(),
                               GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    WriteFile(hFile, py.c_str(), (DWORD)py.size(), &written, nullptr);
    CloseHandle(hFile);
    return true;
}

// ------------------------------------------------------------------
// Login-Dialog HTML
// ------------------------------------------------------------------
static const wchar_t* LOGIN_HTML = LR"HTML(<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="UTF-8">
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:'Segoe UI',sans-serif;background:#111827;color:#e5e7eb;
     display:flex;align-items:center;justify-content:center;height:100vh}
.card{background:#1f2937;border:1px solid #374151;border-radius:12px;
      padding:2rem 2.5rem;width:380px}
.logo{text-align:center;font-size:1.5rem;font-weight:700;color:#f97316;
      margin-bottom:1.75rem;letter-spacing:3px}
label{font-size:.78rem;color:#9ca3af;display:block;margin:12px 0 4px}
input[type=text],input[type=password]{width:100%;padding:9px 12px;
  background:#111827;border:1px solid #374151;border-radius:6px;
  color:#f3f4f6;font-size:.92rem;outline:none;transition:border-color .2s}
input[type=text]:focus,input[type=password]:focus{border-color:#f97316}
.cbrow{display:flex;align-items:center;gap:8px;margin-top:14px;
       font-size:.82rem;color:#9ca3af}
input[type=checkbox]{accent-color:#f97316;width:15px;height:15px}
.err{color:#f87171;font-size:.78rem;margin-top:8px;min-height:18px;text-align:center}
.btn-main{width:100%;margin-top:16px;padding:10px;background:#f97316;
  border:none;border-radius:6px;color:#fff;font-size:.95rem;font-weight:600;
  cursor:pointer;transition:background .2s}
.btn-main:hover{background:#ea6c0a}
.btn-row{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;margin-top:8px}
.btn-sec{padding:8px 4px;background:transparent;border:1px solid #374151;
  border-radius:6px;color:#9ca3af;font-size:.78rem;cursor:pointer;
  transition:border-color .2s,color .2s}
.btn-sec:hover{border-color:#f97316;color:#f97316}
</style>
</head>
<body>
<div class="card">
  <div class="logo">EasyTV</div>
  <label>Benutzername</label>
  <input type="text" id="u" placeholder="Forum-Benutzername" autocomplete="username"/>
  <label>Passwort</label>
  <input type="password" id="p" placeholder="Forum-Passwort" autocomplete="current-password"/>
  <div class="cbrow">
    <input type="checkbox" id="a" checked/>
    <label for="a" style="margin:0">Automatisch anmelden</label>
  </div>
  <div class="err" id="e"></div>
  <button class="btn-main" onclick="go()">Weiter</button>
  <div class="btn-row">
    <button class="btn-sec" onclick="send('mail')">Einweg-Mail</button>
    <button class="btn-sec" onclick="send('forum')">Forum</button>
    <button class="btn-sec" onclick="send('info')">Info</button>
  </div>
</div>
<script>
function go(){
  var u=document.getElementById('u').value.trim();
  var p=document.getElementById('p').value;
  var a=document.getElementById('a').checked;
  if(!u||!p){document.getElementById('e').textContent='Bitte alle Felder ausfüllen.';return;}
  window.chrome.webview.postMessage(JSON.stringify({type:'login',username:u,password:p,auto:a}));
}
function send(t){window.chrome.webview.postMessage(JSON.stringify({type:t}));}
document.addEventListener('keydown',function(e){if(e.key==='Enter')go();});
</script>
</body>
</html>)HTML";

// ------------------------------------------------------------------
// Navigationswächter
// ------------------------------------------------------------------
struct NavWatcher
{
    std::wstring username;
    std::wstring lastForeignDomain;
    int          points{0};
    DWORD        foreignSince{0};
    bool         onForeignPage{false};
    bool         rewarded{false};  // pro_reward nur einmal pro Session

    static std::wstring DomainOf(const std::wstring& url)
    {
        std::wstring d = url;
        auto p = d.find(L"://");
        if (p != std::wstring::npos) d = d.substr(p + 3);
        p = d.find(L'/');
        if (p != std::wstring::npos) d = d.substr(0, p);
        if (d.rfind(L"www.", 0) == 0) d = d.substr(4);
        return d;
    }

    void OnNavigate(const std::wstring& url)
    {
        if (rewarded) return;

        std::wstring domain = DomainOf(url);

        // easy-tv.org oder leer → zurück auf Home
        if (domain == L"easy-tv.org" || domain.empty())
        {
            onForeignPage = false;
            foreignSince  = 0;
            return;
        }

        DWORD now = GetTickCount();

        if (!onForeignPage)
        {
            onForeignPage     = true;
            foreignSince      = now;
            lastForeignDomain = domain;
            points            = 0;
        }
        else if (domain != lastForeignDomain)
        {
            // Zweite andere Domain: war die erste > 3s?
            if (points >= 1 && (now - foreignSince) >= 3000)
            {
                ApiProReward(username);
                rewarded = true;
            }
            lastForeignDomain = domain;
            foreignSince      = now;
        }
        else
        {
            // Gleiche fremde Domain > 3s → ersten Punkt vergeben
            if (points == 0 && (now - foreignSince) >= 3000)
                ++points;
        }
    }
};

// ------------------------------------------------------------------
// Gemeinsame WebView2-Hilfsfunktion: Environment + Controller erstellen
// (vermeidet Codeduplizierung zwischen Login- und Forum-Dialog)
// ------------------------------------------------------------------
struct WebViewContext
{
    HWND                            hWnd{nullptr};
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2>           webview;
};

// ------------------------------------------------------------------
// Login-Dialog
// ------------------------------------------------------------------
struct LoginResult
{
    bool         accepted{false};
    std::wstring username;
    std::wstring password;
    bool         autoLogin{false};
};

static LoginResult ShowLoginDialogImpl()
{
    LoginResult result;

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    constexpr wchar_t CLS[] = L"EasyTvAuthLoginClass";

    // WndProc mit WM_DESTROY
    struct LoginWndProc {
        static LRESULT CALLBACK Proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
            if (msg == WM_DESTROY) PostQuitMessage(0);
            return DefWindowProcW(hw, msg, wp, lp);
        }
    };

    WNDCLASSW wc{};
    wc.lpfnWndProc   = LoginWndProc::Proc;
    wc.hInstance     = hInst;
    wc.lpszClassName = CLS;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon         = LoadIconW(hInst, L"IDI_MAIN_ICON");
    RegisterClassW(&wc);

    // Nicht-resizable, zentriert
    const int W = 440, H = 400;
    const int X = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int Y = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND hWnd = CreateWindowExW(WS_EX_APPWINDOW, CLS, L"EasyTV [" EASYTV_AUTH_BUILD L"]",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                X, Y, W, H, nullptr, nullptr, hInst, nullptr);
    if (!hWnd) { UnregisterClassW(CLS, hInst); return result; }

    ShowWindow(hWnd, SW_SHOW);
    UpdateWindow(hWnd);

    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2>           webview;

    // FIX: userDataFolder gesetzt + HRESULTs werden ausgewertet. Vorher wurden
    // alle Fehler verschluckt -> weisses Fenster ohne jede Meldung.
    HRESULT hrEnv = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, GetWebViewUserDataFolder().c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [&](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT
        {
            if (FAILED(hr) || !env)
            {
                ReportWebViewError(hWnd, L"Environment", hr);
                PostMessageW(hWnd, WM_CLOSE, 0, 0);
                return hr;
            }

            env->CreateCoreWebView2Controller(hWnd,
            Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT
            {
                if (FAILED(hr2) || !ctrl)
                {
                    ReportWebViewError(hWnd, L"Controller", hr2);
                    PostMessageW(hWnd, WM_CLOSE, 0, 0);
                    return FAILED(hr2) ? hr2 : E_FAIL;
                }
                controller = ctrl;
                controller->get_CoreWebView2(&webview);

                // Alles sperren
                ComPtr<ICoreWebView2Settings> s;
                if (SUCCEEDED(webview->get_Settings(&s)))
                {
                    s->put_IsScriptEnabled(TRUE);
                    s->put_AreDefaultContextMenusEnabled(FALSE);
                    s->put_AreDevToolsEnabled(FALSE);
                    s->put_IsStatusBarEnabled(FALSE);
                    s->put_IsZoomControlEnabled(FALSE);
                }

                RECT bounds; GetClientRect(hWnd, &bounds);
                controller->put_Bounds(bounds);

                // Nachrichten empfangen
                EventRegistrationToken tok;
                webview->add_WebMessageReceived(
                    Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                    [&](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT
                    {
                        LPWSTR msg = nullptr;
                        if (FAILED(args->TryGetWebMessageAsString(&msg)) || !msg) return S_OK;
                        std::string json = Narrow(std::wstring(msg));
                        CoTaskMemFree(msg);

                        std::string type = JsonStr(json, "type");

                        if (type == "login")
                        {
                            result.username  = Widen(JsonStr(json, "username"));
                            result.password  = Widen(JsonStr(json, "password"));
                            result.autoLogin = (json.find("\"auto\":true") != std::string::npos);
                            result.accepted  = true;
                            // WM_CLOSE -> WM_DESTROY -> PostQuitMessage -> Loop endet sauber
                            PostMessageW(hWnd, WM_CLOSE, 0, 0);
                        }
                        else if (type == "mail")
                        {
                            // FIX: vorher ShellExecuteW -> oeffnete den System-Browser
                            // ohne Adblock. Jetzt der eigene EasyTV-Browser (Adblock an).
                            EASYTV::OpenWeb("https://10minutemail.net", true,
                                            "EasyTV - Einweg-Mail");
                        }
                        else if (type == "forum")
                        {
                            // FIX: vorher ShellExecuteW -> oeffnete den System-Browser
                            // ohne Adblock. Jetzt der eigene EasyTV-Browser (Adblock an).
                            EASYTV::OpenWeb("https://easy-tv.org", true,
                                            "EasyTV - Forum");
                        }
                        else if (type == "info")
                        {
                            MessageBoxW(hWnd,
                                L"So kannst du EasyTV nutzen:\n\n"
                                L"1. Registriere dich kostenlos im EasyTV-Forum\n"
                                L"   easy-tv.org\n\n"
                                L"2. Nutze 'Einweg-Mail' falls du keine echte\n"
                                L"   E-Mail-Adresse angeben möchtest.\n\n"
                                L"3. Melde dich hier mit deinen Forum-Zugangsdaten\n"
                                L"   an und klicke auf 'Weiter'.\n\n"
                                L"Ohne Registrierung kann EasyTV nicht gestartet werden.",
                                L"EasyTV – Info", MB_ICONINFORMATION | MB_OK);
                        }
                        return S_OK;
                    }).Get(), &tok);

                webview->NavigateToString(LOGIN_HTML);
                return S_OK;
            }).Get());
            return S_OK;
        }).Get());

    // FIX: Die alte Loop brach bei done==true sofort ab. Dadurch blieb das
    // gepostete WM_CLOSE unverarbeitet, DestroyWindow() feuerte danach
    // PostQuitMessage(0) und das WM_QUIT blieb in der Thread-Queue liegen.
    // Die naechste Loop (ShowForumWebView) bekam dieses WM_QUIT sofort und
    // beendete sich, bevor WebView2 ueberhaupt initialisiert war.
    // Schlaegt der Aufruf schon synchron fehl (z.B. WebView2-Runtime fehlt),
    // feuert der Callback NIE - dann gar nicht erst in die Loop gehen.
    if (FAILED(hrEnv))
    {
        ReportWebViewError(hWnd, L"CreateCoreWebView2EnvironmentWithOptions", hrEnv);
        DestroyWindow(hWnd);
        UnregisterClassW(CLS, hInst);
        DrainPendingQuit();
        return result;
    }

    // Jetzt laeuft die Loop regulaer bis WM_QUIT durch.
    DrainPendingQuit();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (webview)    webview.Reset();
    if (controller) { controller->Close(); controller.Reset(); }
    if (IsWindow(hWnd)) DestroyWindow(hWnd);
    UnregisterClassW(CLS, hInst);

    return result;
}

// ------------------------------------------------------------------
// Forum-WebView (eingeschränkt: nur easy-tv.org, kein Adblock,
// keine Toolbar, Navigationswächter aktiv)
// ------------------------------------------------------------------
static void ShowForumWebViewImpl(const std::wstring& username)
{
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    constexpr wchar_t CLS[] = L"EasyTvAuthForumClass";

    struct ForumWndProc {
        static LRESULT CALLBACK Proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
            if (msg == WM_DESTROY) PostQuitMessage(0);
            return DefWindowProcW(hw, msg, wp, lp);
        }
    };

    WNDCLASSW wc{};
    wc.lpfnWndProc   = ForumWndProc::Proc;
    wc.hInstance     = hInst;
    wc.lpszClassName = CLS;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon         = LoadIconW(hInst, L"IDI_MAIN_ICON");
    RegisterClassW(&wc);

    const int W = 1100, H = 780;
    const int X = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int Y = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND hWnd = CreateWindowExW(0, CLS, L"EasyTV – Bitte im Forum anmelden",
                                WS_OVERLAPPEDWINDOW,
                                X, Y, W, H, nullptr, nullptr, hInst, nullptr);
    if (!hWnd) { UnregisterClassW(CLS, hInst); return; }

    ShowWindow(hWnd, SW_SHOW);
    UpdateWindow(hWnd);

    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2>           webview;
    NavWatcher watcher;
    watcher.username = username;

    HRESULT hrEnv = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, GetWebViewUserDataFolder().c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [&](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT
        {
            if (FAILED(hr) || !env)
            {
                ReportWebViewError(hWnd, L"Environment", hr);
                PostMessageW(hWnd, WM_CLOSE, 0, 0);
                return hr;
            }

            env->CreateCoreWebView2Controller(hWnd,
            Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT
            {
                if (FAILED(hr2) || !ctrl)
                {
                    ReportWebViewError(hWnd, L"Controller", hr2);
                    PostMessageW(hWnd, WM_CLOSE, 0, 0);
                    return FAILED(hr2) ? hr2 : E_FAIL;
                }
                controller = ctrl;
                controller->get_CoreWebView2(&webview);

                // Alles sperren außer Script
                ComPtr<ICoreWebView2Settings> s;
                if (SUCCEEDED(webview->get_Settings(&s)))
                {
                    s->put_IsScriptEnabled(TRUE);
                    s->put_AreDefaultContextMenusEnabled(FALSE);
                    s->put_AreDevToolsEnabled(FALSE);
                    s->put_IsStatusBarEnabled(FALSE);
                    s->put_IsZoomControlEnabled(FALSE);
                }

                RECT bounds; GetClientRect(hWnd, &bounds);
                controller->put_Bounds(bounds);

                // Navigationswächter
                EventRegistrationToken navTok;
                webview->add_NavigationCompleted(
                    Callback<ICoreWebView2NavigationCompletedEventHandler>(
                    [&](ICoreWebView2* wv, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT
                    {
                        LPWSTR uri = nullptr;
                        if (SUCCEEDED(wv->get_Source(&uri)) && uri)
                        {
                            watcher.OnNavigate(std::wstring(uri));
                            CoTaskMemFree(uri);
                        }
                        return S_OK;
                    }).Get(), &navTok);

                webview->Navigate(L"https://easy-tv.org");
                return S_OK;
            }).Get());
            return S_OK;
        }).Get());

    if (FAILED(hrEnv))
    {
        ReportWebViewError(hWnd, L"CreateCoreWebView2EnvironmentWithOptions", hrEnv);
        DestroyWindow(hWnd);
        UnregisterClassW(CLS, hInst);
        DrainPendingQuit();
        return;
    }

    // FIX: alte WM_QUIT-Reste verwerfen, sonst endet diese Loop sofort und
    // das Forumfenster bleibt leer / schliesst sich direkt wieder.
    DrainPendingQuit();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (webview)    webview.Reset();
    if (controller) { controller->Close(); controller.Reset(); }
    if (IsWindow(hWnd)) DestroyWindow(hWnd);
    UnregisterClassW(CLS, hInst);
}

// ------------------------------------------------------------------
// STA-Wrapper
// ------------------------------------------------------------------
// FIX (Hauptursache fuer das weisse Fenster):
// WinMain.cpp ruft CoInitializeEx(nullptr, COINIT_MULTITHREADED) auf, der
// Hauptthread ist also MTA. WebView2 laeuft aber ausschliesslich in einem
// Single-Threaded Apartment. Auf einem MTA-Thread schlaegt die Environment-
// Erstellung fehl bzw. der Completed-Handler feuert nie -> Fenster bleibt weiss.
// EasyTvWebView.cpp umgeht das bereits, indem es einen eigenen Thread mit
// COINIT_APARTMENTTHREADED oeffnet. Genau das machen wir hier auch: eigener
// STA-Thread, auf den wir warten (join), damit RunStartup blockierend bleibt.
static LoginResult ShowLoginDialog()
{
    LoginResult result;

    std::thread sta([&result]()
    {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        result = ShowLoginDialogImpl();
        if (SUCCEEDED(hr))
            CoUninitialize();
    });
    sta.join();

    return result;
}

static void ShowForumWebView(const std::wstring& username)
{
    std::thread sta([&username]()
    {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ShowForumWebViewImpl(username);
        if (SUCCEEDED(hr))
            CoUninitialize();
    });
    sta.join();
}

// ------------------------------------------------------------------
// Hauptfunktion
// ------------------------------------------------------------------
bool RunStartup()
{
    DebugLog("=== RunStartup, Build " + Narrow(EASYTV_AUTH_BUILD) + " ===");
    DebugLog("EXE-Ordner: " + Narrow(GetExeDir()));

    // Internetverbindung prüfen
    if (!HasInternet())
    {
        MessageBoxW(nullptr,
            L"Keine Internetverbindung.\n"
            L"EasyTV benötigt eine aktive Verbindung zum Start.",
            L"EasyTV", MB_ICONERROR | MB_OK | MB_TOPMOST);
        return false;
    }

    std::wstring username, password;
    bool firstStart = !LoadCredentials(username, password);

    // FIX: Gespeicherte Zugangsdaten koennen veraltet sein (Passwort im Forum
    // geaendert, Account geloescht). Dann verwerfen und wie Erststart behandeln,
    // statt mit toten Daten in die is_online-Schleife zu laufen.
    if (!firstStart && !ApiAuthenticate(username, password))
    {
        ClearCredentials();
        username.clear();
        password.clear();
        firstStart = true;
    }

    // ------------------------------------------------------------------
    // ERSTSTART
    // ------------------------------------------------------------------
    if (firstStart)
    {
        while (true)
        {
            LoginResult lr = ShowLoginDialog();

            if (!lr.accepted)
                return false; // Dialog geschlossen → nicht starten

            if (!ApiAuthenticate(lr.username, lr.password))
            {
                // Diagnose: zeigt HTTP-Status und Rohantwort des Servers.
                // Ohne das ist nicht unterscheidbar, ob wirklich die Zugangsdaten
                // falsch sind oder ob die API gar nicht sauber antwortet
                // (404, Cloudflare-Seite, PHP-Fehler, leere Antwort ...).
                std::wstring info =
                    L"Anmeldung fehlgeschlagen.\n\n"
                    L"HTTP-Status: " + std::to_wstring(g_lastAuthStatus) + L"\n"
                    L"Antwortlänge: " + std::to_wstring(g_lastAuthResponse.size()) +
                    L" Bytes\n\nServer-Antwort:\n";

                if (g_lastAuthResponse.empty())
                    info += L"(leer - Server nicht erreichbar oder Request abgelehnt)";
                else
                    info += Widen(g_lastAuthResponse.substr(0, 600));

                info += L"\n\nDetails auch in easytv_auth.log neben der EXE.";

                MessageBoxW(nullptr, info.c_str(),
                            L"EasyTV – Login-Diagnose", MB_ICONWARNING | MB_OK | MB_TOPMOST);
                continue; // nochmal
            }

            username = lr.username;
            password = lr.password;

            if (lr.autoLogin)
                SaveCredentials(username, password);

            break;
        }
    }

    // ------------------------------------------------------------------
    // FOLGESTART (und direkt nach Erststart)
    // ------------------------------------------------------------------
    // FIX: Die alte while(true)-Schleife hatte keine Abbruchbedingung. War der
    // User dauerhaft nicht im Forum online, lief EasyTV in eine Endlosschleife
    // aus MessageBoxen und startete nie. Jetzt: begrenzte Versuche + Abbruch.
    constexpr int MAX_ONLINE_RETRIES = 3;

    for (int attempt = 0; ; ++attempt)
    {
        if (!ApiIsOnline(username))
        {
            if (attempt >= MAX_ONLINE_RETRIES)
            {
                MessageBoxW(nullptr,
                    L"Du konntest nicht im Forum angemeldet werden.\n"
                    L"Bitte melde dich unter easy-tv.org an\n"
                    L"und starte EasyTV danach erneut.",
                    L"EasyTV", MB_ICONWARNING | MB_OK | MB_TOPMOST);
                return false;
            }

            // Nicht online → Forum-WebView
            MessageBoxW(nullptr,
                L"Du bist nicht im Forum angemeldet.\n"
                L"Bitte melde dich im Forum an\n"
                L"und schließe dann dieses Fenster.",
                L"EasyTV", MB_ICONINFORMATION | MB_OK | MB_TOPMOST);

            ShowForumWebView(username);

            // Nach Schließen erneut prüfen
            if (!ApiIsOnline(username))
                continue; // nochmal
        }

        // Online → Pro prüfen
        std::string proUrl = ApiProCheck(username);
        if (!proUrl.empty())
        {
            if (DownloadAdvancedSettings(proUrl))
            {
                InjectServiceEntry();
                CreateServicePy();
            }
        }

        break; // starten
    }

    return true;
}

// ------------------------------------------------------------------
// Zugangsdaten manuell ändern
// ------------------------------------------------------------------
// Zeigt denselben Login-Dialog wie beim Erststart, unabhängig vom
// aktuellen Anmeldestatus. Bei erfolgreicher Anmeldung werden die neuen
// Zugangsdaten gespeichert und die alten ersetzt.
// Rückgabe: true = Zugangsdaten wurden geändert, false = Dialog
// abgebrochen oder Login fehlgeschlagen und Nutzer hat aufgegeben.
//
// Aufruf z.B. per Kommandozeilen-Schalter "--change-login" (siehe WinMain.cpp)
// oder aus einem Menüpunkt im Skin heraus (System.Exec auf die EXE mit
// diesem Schalter).
bool ShowChangeCredentialsDialog()
{
    DebugLog("=== ShowChangeCredentialsDialog ===");

    if (!HasInternet())
    {
        MessageBoxW(nullptr,
            L"Keine Internetverbindung.\n"
            L"Die Zugangsdaten können ohne Internet nicht geändert werden.",
            L"EasyTV", MB_ICONERROR | MB_OK | MB_TOPMOST);
        return false;
    }

    while (true)
    {
        LoginResult lr = ShowLoginDialog();

        if (!lr.accepted)
            return false; // Dialog geschlossen -> nichts geändert

        if (!ApiAuthenticate(lr.username, lr.password))
        {
            std::wstring info =
                L"Anmeldung fehlgeschlagen.\n\n"
                L"HTTP-Status: " + std::to_wstring(g_lastAuthStatus) + L"\n"
                L"Antwortlänge: " + std::to_wstring(g_lastAuthResponse.size()) +
                L" Bytes\n\nServer-Antwort:\n";

            if (g_lastAuthResponse.empty())
                info += L"(leer - Server nicht erreichbar oder Request abgelehnt)";
            else
                info += Widen(g_lastAuthResponse.substr(0, 600));

            info += L"\n\nDetails auch in easytv_auth.log neben der EXE.";

            MessageBoxW(nullptr, info.c_str(),
                        L"EasyTV – Login-Diagnose", MB_ICONWARNING | MB_OK | MB_TOPMOST);
            continue; // nochmal versuchen
        }

        // Neue Zugangsdaten übernehmen; alte verwerfen. Bei "Zugangsdaten
        // ändern" macht ein Login ohne Speichern keinen Sinn, daher immer
        // speichern - unabhängig vom "Automatisch anmelden"-Häkchen.
        ClearCredentials();
        SaveCredentials(lr.username, lr.password);

        MessageBoxW(nullptr,
            L"Zugangsdaten wurden erfolgreich geändert.",
            L"EasyTV", MB_ICONINFORMATION | MB_OK | MB_TOPMOST);

        return true;
    }
}

} // namespace EasyTvAuth

#endif // TARGET_WINDOWS

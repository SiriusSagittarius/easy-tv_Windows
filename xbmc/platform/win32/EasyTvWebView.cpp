/*
 * EasyTV WebView (WebView2) - Implementierung
 */

#ifdef TARGET_WINDOWS

#include "EasyTvWebView.h"

#include <windows.h>
#include <shlobj.h>
#include <winhttp.h>
#include <shellapi.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")
#include <wrl.h>
#include <wrl/implements.h>
// WebView2 SDK (Pfad-Aufloesung zentral in EasyTvWebView2Sdk.h)
#include "EasyTvWebView2Sdk.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <sstream>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
// WebView2LoaderStatic.lib: Der Suchpfad dorthin wird in der CMakeLists.txt
// per link_directories() gesetzt (WEBVIEW2_SDK_DIR). Hier nur der Name.
// WebView2LoaderStatic.lib wird in EasyTvWebView2Sdk.h gelinkt.

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace
{

// ------------------------------------------------------------------
// KONFIGURATION
// ------------------------------------------------------------------
// Server-URL der Werbe-Blockliste (eine Domain pro Zeile, # = Kommentar)
constexpr wchar_t BLOCKLIST_HOST[] = L"easy-tv.org";
constexpr wchar_t BLOCKLIST_PATH[] = L"/apis/easytvwin/blocklist/blocklist.txt";
constexpr INTERNET_PORT BLOCKLIST_PORT = INTERNET_DEFAULT_HTTPS_PORT;

constexpr wchar_t WND_CLASS[] = L"EasyTvWebViewClass";
constexpr int WND_WIDTH  = 1280;
constexpr int WND_HEIGHT = 860;

// ------------------------------------------------------------------
// Fenster-Zustand: thread_local, damit MEHRERE Fenster gleichzeitig
// laufen koennen. Jedes Fenster laeuft in einem eigenen Thread und hat
// dadurch seine eigene Kopie dieser Variablen.
// ------------------------------------------------------------------
thread_local HWND                            t_hWnd{nullptr};
thread_local ComPtr<ICoreWebView2Controller> t_controller;
thread_local ComPtr<ICoreWebView2>           t_webview;
thread_local ComPtr<ICoreWebView2Environment> t_environment;
thread_local bool         t_adblockEnabled{true};
thread_local bool         t_isFullscreen{false};
thread_local RECT         t_windowedRect{};

// Wie viele WebView-Fenster sind gerade offen? (max. 3)
std::atomic<int> g_windowCount{0};
constexpr int MAX_WINDOWS = 3;

// Werbe-Blockliste: Domains (lowercase). Zugriff über Mutex, da sie
// im Netzwerk-Thread geladen und im WebView-Callback gelesen wird.
std::set<std::string> g_blocklist;
std::mutex            g_blocklistMutex;

// Vom Nutzer per Klick-zum-Blocken hinzugefuegte Domains (Teilmenge von
// g_blocklist). Diese werden in userdata\\easytv_blocked_domains.txt
// gespeichert und beim Start wieder geladen.
std::set<std::string> g_userBlocked;

std::wstring GetUserDataDir(); // definiert weiter unten (EasyTV-Block)

// EasyTV: Clean-Modus (Login-Fenster). In diesem Modus ist der Adblocker
// komplett aus und laesst sich auch nicht ueber das Kontextmenue aktivieren.
thread_local bool t_cleanMode{false};
thread_local std::wstring t_startUrl; // Start-URL (fuer Home-Button)

// ------------------------------------------------------------------
// EasyTV: Browser-Toolbar (Zurueck/Vor/Reload/Home + Adresszeile +
// Favoriten-Stern + Downloads + 3-Punkte-Menue)
// ------------------------------------------------------------------
constexpr int TOOLBAR_HEIGHT = 40;
constexpr int TB_BTN         = 32;  // Button-Kantenlaenge
constexpr int TB_PAD         = 4;

enum ToolbarIds
{
  IDC_TB_BACK = 2001,
  IDC_TB_FWD,
  IDC_TB_RELOAD,
  IDC_TB_HOME,
  IDC_TB_URL,
  IDC_TB_FAV,
  IDC_TB_DOWNLOADS,
  IDC_TB_MENU,
};

thread_local HWND  t_tbBack{nullptr}, t_tbFwd{nullptr}, t_tbReload{nullptr},
                   t_tbHome{nullptr}, t_tbUrl{nullptr}, t_tbFav{nullptr},
                   t_tbDl{nullptr},   t_tbMenu{nullptr};
thread_local HFONT t_tbFont{nullptr}, t_tbSymFont{nullptr};

void CreateToolbar(HWND hWnd);
void LayoutToolbar(HWND hWnd);
void ShowToolbar(bool show);
void UpdateToolbarState();
void NavigateFromUrlBar();
void ShowMainMenu(HWND hWnd);

// ------------------------------------------------------------------
// Hilfsfunktionen: String-Konvertierung
// ------------------------------------------------------------------
std::wstring Widen(const std::string& s)
{
  if (s.empty()) return {};
  int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  std::wstring w(len, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], len);
  return w;
}

std::string Narrow(const std::wstring& w)
{
  if (w.empty()) return {};
  int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(len, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], len, nullptr, nullptr);
  return s;
}

std::string ToLower(std::string s)
{
  for (char& c : s) c = (char)tolower((unsigned char)c);
  return s;
}

// Domain (host) aus einer URL extrahieren, lowercase, ohne "www."
std::string HostFromUrl(const std::string& url)
{
  std::string u = url;
  // Schema entfernen
  auto pos = u.find("://");
  if (pos != std::string::npos)
    u = u.substr(pos + 3);
  // Pfad/Query abschneiden
  pos = u.find_first_of("/?#");
  if (pos != std::string::npos)
    u = u.substr(0, pos);
  // Port abschneiden
  pos = u.find(':');
  if (pos != std::string::npos)
    u = u.substr(0, pos);
  u = ToLower(u);
  if (u.rfind("www.", 0) == 0)
    u = u.substr(4);
  return u;
}

// Prüft, ob ein Host (oder eine seiner Elterndomains) auf der Blockliste steht.
// z.B. ads.example.com wird geblockt, wenn example.com auf der Liste ist.
bool IsBlocked(const std::string& host)
{
  if (!t_adblockEnabled)   // Adblock aus (Schalter oder Clean-Modus)
    return false;

  // EasyTV: KEINE Whitelist mehr - der Adblocker macht keine Ausnahmen,
  // auch nicht fuer easy-tv.org.

  std::lock_guard<std::mutex> lock(g_blocklistMutex);
  if (g_blocklist.empty())
    return false;

  std::string h = host;
  while (!h.empty())
  {
    if (g_blocklist.count(h))
      return true;
    auto dot = h.find('.');
    if (dot == std::string::npos)
      break;
    h = h.substr(dot + 1); // eine Ebene hoch: ads.example.com -> example.com -> com
  }
  return false;
}

// ------------------------------------------------------------------
// Blockliste per HTTPS laden (Host/Pfad frei waehlbar).
// Rueckgabe: Anzahl geladener Domains, -1 bei Downloadfehler.
// ------------------------------------------------------------------
int LoadBlocklistFrom(const std::wstring& host, const std::wstring& path, bool secure)
{
  std::string content;
  bool gotResponse = false;

  HINTERNET hSession = WinHttpOpen(L"EasyTV-WebView/1.0",
                                   WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession) return -1;

  HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(),
                                      secure ? INTERNET_DEFAULT_HTTPS_PORT
                                             : INTERNET_DEFAULT_HTTP_PORT, 0);
  if (hConnect)
  {
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            secure ? WINHTTP_FLAG_SECURE : 0);
    if (hRequest)
    {
      if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(hRequest, nullptr))
      {
        DWORD avail = 0;
        do
        {
          avail = 0;
          if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0)
            break;
          std::vector<char> buf(avail);
          DWORD read = 0;
          if (WinHttpReadData(hRequest, buf.data(), avail, &read))
            content.append(buf.data(), read);
        } while (avail > 0);
        gotResponse = true;
      }
      WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
  }
  WinHttpCloseHandle(hSession);

  if (!gotResponse)
    return -1;

  // Parsen: eine Domain pro Zeile, # = Kommentar
  std::set<std::string> parsed;
  std::istringstream iss(content);
  std::string line;
  while (std::getline(iss, line))
  {
    // Whitespace + CR entfernen
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
      line.pop_back();
    size_t start = line.find_first_not_of(" \t");
    if (start == std::string::npos) continue;
    line = line.substr(start);
    if (line.empty() || line[0] == '#') continue;

    // Falls jemand eine ganze URL einträgt, nur den Host nehmen
    std::string host = (line.find("://") != std::string::npos) ? HostFromUrl(line) : ToLower(line);
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    if (!host.empty())
      parsed.insert(host);
  }

  std::lock_guard<std::mutex> lock(g_blocklistMutex);
  // Neue Liste ersetzt die geladene Server-/URL-Liste komplett;
  // die eigenen Klick-zum-Blocken-Domains bleiben erhalten.
  g_blocklist = g_userBlocked;
  for (const auto& d : parsed)
    g_blocklist.insert(d);
  return (int)parsed.size();
}

// Bequemer Aufruf mit dem EasyTV-Standardserver
int LoadDefaultBlocklist()
{
  return LoadBlocklistFrom(BLOCKLIST_HOST, BLOCKLIST_PATH, true);
}

// "https://host/pfad" in Host+Pfad zerlegen. Rueckgabe false bei Murks.
bool ParseHttpUrlW(const std::wstring& url, std::wstring& host,
                   std::wstring& path, bool& secure)
{
  secure = url.rfind(L"https://", 0) == 0;
  const bool http = url.rfind(L"http://", 0) == 0;
  if (!secure && !http)
    return false;
  const size_t off = secure ? 8 : 7;
  const size_t slash = url.find(L'/', off);
  host = (slash == std::wstring::npos) ? url.substr(off) : url.substr(off, slash - off);
  path = (slash == std::wstring::npos) ? L"/" : url.substr(slash);
  return !host.empty();
}

// --- Persistenz der eigenen (per Klick geblockten) Domains ---
std::wstring UserBlockedFilePath()
{
  return GetUserDataDir() + L"\\easytv_blocked_domains.txt";
}

void SaveUserBlockedDomains() // g_blocklistMutex muss gehalten sein!
{
  std::string out;
  for (const auto& d : g_userBlocked)
    out += d + "\r\n";

  HANDLE hFile = CreateFileW(UserBlockedFilePath().c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return;
  DWORD written = 0;
  WriteFile(hFile, out.c_str(), (DWORD)out.size(), &written, nullptr);
  CloseHandle(hFile);
}

void EnsureUserBlockedLoaded()
{
  static std::once_flag once;
  std::call_once(once, []
  {
    HANDLE hFile = CreateFileW(UserBlockedFilePath().c_str(), GENERIC_READ,
                               FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
      return;
    std::string content;
    char buf[4096];
    DWORD read = 0;
    while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
      content.append(buf, read);
    CloseHandle(hFile);

    std::lock_guard<std::mutex> lock(g_blocklistMutex);
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line))
    {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
      if (!line.empty())
      {
        g_userBlocked.insert(line);
        g_blocklist.insert(line);
      }
    }
  });
}

// Eine Domain zur Laufzeit blocken (von "Klick-zum-Blocken") + speichern
void AddBlockedDomain(const std::string& host)
{
  if (host.empty()) return;
  std::lock_guard<std::mutex> lock(g_blocklistMutex);
  g_blocklist.insert(host);
  g_userBlocked.insert(host);
  SaveUserBlockedDomains();
}

// Eigene Domain wieder freigeben + speichern
void RemoveBlockedDomain(const std::string& host)
{
  std::lock_guard<std::mutex> lock(g_blocklistMutex);
  g_userBlocked.erase(host);
  g_blocklist.erase(host);
  SaveUserBlockedDomains();
}

// ------------------------------------------------------------------
// JavaScript, das bei jedem Seitenload injiziert wird:
// "Klick-zum-Blocken" - Strg+Shift+Klick auf ein Element meldet dessen
// Quell-URL an C++ (über window.chrome.webview.postMessage).
// ------------------------------------------------------------------
const wchar_t* BLOCK_PICKER_SCRIPT = LR"JS(
(function() {
  if (window.__easytvPickerInstalled) return;
  window.__easytvPickerInstalled = true;

  // Per Menue aktivierbar: der NAECHSTE normale Klick blockt dann
  window.__easytvPickerArm = function() {
    window.__easytvPickerArmed = true;
    document.documentElement.style.cursor = 'crosshair';
  };

  document.addEventListener('click', function(e) {
    // Strg+Shift+Klick ODER per Menue scharf geschaltet
    if (!(e.ctrlKey && e.shiftKey) && !window.__easytvPickerArmed) return;
    if (window.__easytvPickerArmed) {
      window.__easytvPickerArmed = false;
      document.documentElement.style.cursor = '';
    }
    e.preventDefault();
    e.stopPropagation();

    var el = e.target;
    var url = '';
    // Quell-URL des Elements ermitteln (Bild, iframe, Script, Link, Hintergrundbild)
    if (el.src) url = el.src;
    else if (el.href) url = el.href;
    else {
      var bg = window.getComputedStyle(el).backgroundImage;
      var m = bg && bg.match(/url\(["']?([^"')]+)["']?\)/);
      if (m) url = m[1];
    }
    // Falls direkt nichts gefunden: nächstes Eltern-iframe/-Bild suchen
    if (!url) {
      var p = el.closest('iframe, img, a');
      if (p) url = p.src || p.href || '';
    }

    if (url) {
      window.chrome.webview.postMessage(JSON.stringify({ type: 'block', url: url }));
      // sofort optisch ausblenden als Feedback
      el.style.display = 'none';
    }
  }, true);
})();
)JS";

// ------------------------------------------------------------------
// JS-Funktionen aus dem Android-Browser-Addon (WebViewUtils.java),
// hier auf Knopfdruck ausführbar (nicht automatisch).
// ------------------------------------------------------------------

// Taste F2: Werbung / Popups / Overlays per CSS-Selektor entfernen
const wchar_t* JS_REMOVE_ADS = LR"JS(
(function() {
  try {
    var selectors = [
      '.popup', '.modal', '#ad', '.ads', '.advertisement',
      '.overlay', '#cookie-banner', '[aria-label*="Cookies"]',
      '[class*="popup"]', '[id*="popup"]', '[id*="cookie"]',
      '.videoAdUi', '.ytp-ad-module', '.vjs-overlay-ad',
      '.jw-overlay', '.jwplayer-ads', '.jw-ad', '.vjs-ad-overlay'
    ];
    for (var i = 0; i < selectors.length; i++) {
      var elements = document.querySelectorAll(selectors[i]);
      for (var j = 0; j < elements.length; j++) {
        elements[j].remove();
      }
    }
    var closeButtons = document.querySelectorAll(
      '[class*="close"], [class*="Close"], [id*="close"], button[aria-label="Schließen"]'
    );
    for (var k = 0; k < closeButtons.length; k++) {
      if (closeButtons[k].offsetParent !== null) closeButtons[k].click();
    }
    var continueButtons = document.querySelectorAll('button, a');
    for (var m = 0; m < continueButtons.length; m++) {
      var text = continueButtons[m].innerText || '';
      if (text.match(/(weiter|continue|watch now|skip)/i)) {
        continueButtons[m].click();
      }
    }
  } catch(e) { console.log('AdBlock-Fehler:', e); }
})();
)JS";

// Taste F3: Cookie-Banner automatisch akzeptieren/wegklicken
const wchar_t* JS_ACCEPT_COOKIES = LR"JS(
(function() {
  try {
    const selectors = [
      '[id*="accept"]',
      '[class*="accept"]',
      '[id*="consent"]',
      '[class*="consent"]',
      '[id*="cookie"]',
      '[class*="cookie"]',
      '[id*="agree"]',
      '[class*="agree"]',
      'button[aria-label*="akzeptieren"]'
    ];
    let clicked = false;
    for (let i = 0; i < selectors.length; i++) {
      const elements = document.querySelectorAll(selectors[i]);
      for (let j = 0; j < elements.length; j++) {
        const el = elements[j];
        if (el.offsetParent !== null && typeof el.click === 'function') {
          el.click();
          clicked = true;
          break;
        }
      }
      if (clicked) break;
    }
  } catch(e) { console.log('Cookie-Akzeptanz-Fehler:', e); }
})();
)JS";

// Taste F4: Klick-Hijacking blocken (target="_blank"-Links neutralisieren)
const wchar_t* JS_BLOCK_HIJACK = LR"JS(
(function() {
  var links = document.querySelectorAll('a[target="_blank"]');
  for (var i = 0; i < links.length; i++) {
    links[i].addEventListener('click', function(e) {
      e.preventDefault();
      e.stopPropagation();
    }, true);
  }
})();
)JS";

// Ein Script im aktuellen Dokument ausführen (für die Knopfdruck-Funktionen)
void RunScript(const wchar_t* js)
{
  if (t_webview)
    t_webview->ExecuteScript(js, nullptr);
}

// ------------------------------------------------------------------
void ToggleFullscreen(HWND hWnd)
{
  if (!t_isFullscreen)
  {
    GetWindowRect(hWnd, &t_windowedRect);
    SetWindowLongPtr(hWnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfo(hMon, &mi);
    SetWindowPos(hWnd, HWND_TOP,
                 mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_FRAMECHANGED);
    t_isFullscreen = true;
    ShowToolbar(false);
  }
  else
  {
    SetWindowLongPtr(hWnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowPos(hWnd, nullptr,
                 t_windowedRect.left, t_windowedRect.top,
                 t_windowedRect.right - t_windowedRect.left,
                 t_windowedRect.bottom - t_windowedRect.top,
                 SWP_FRAMECHANGED | SWP_NOZORDER);
    t_isFullscreen = false;
    ShowToolbar(true);
  }
}

// ------------------------------------------------------------------
// Zoom (Strg +/-/0)
// ------------------------------------------------------------------
void ChangeZoom(double delta)
{
  if (!t_controller) return;
  double zoom = 1.0;
  t_controller->get_ZoomFactor(&zoom);
  zoom += delta;
  if (zoom < 0.25) zoom = 0.25;
  if (zoom > 4.0)  zoom = 4.0;
  t_controller->put_ZoomFactor(zoom);
}

void ResetZoom()
{
  if (t_controller)
    t_controller->put_ZoomFactor(1.0);
}

// ------------------------------------------------------------------
// Benutzerdaten-Ordner (Cookies/Login bleiben erhalten)
// Jetzt portabel neben der EXE im Ordner "webview2"
// ------------------------------------------------------------------
std::wstring GetUserDataFolder()
{
  wchar_t exePath[MAX_PATH]{};
  if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
    return L"";

  // Dateinamen abschneiden -> Ordner der EXE
  std::wstring dir(exePath);
  size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos)
    dir = dir.substr(0, slash);

  std::wstring webviewDir = dir + L"\\webview2";
  CreateDirectoryW(webviewDir.c_str(), nullptr); // legt an, falls nicht vorhanden
  return webviewDir;
}

void ResizeWebView(HWND hWnd)
{
  if (t_controller)
  {
    RECT rc;
    GetClientRect(hWnd, &rc);
    if (!t_isFullscreen)
      rc.top += TOOLBAR_HEIGHT;  // Platz fuer die Browser-Toolbar
    t_controller->put_Bounds(rc);
  }
}

// ------------------------------------------------------------------
// Nachrichten vom injizierten JS verarbeiten (Klick-zum-Blocken)
// ------------------------------------------------------------------
// Vorwaertsdeklarationen (Definitionen weiter unten im EasyTV-Block)
void AddCurrentUrlToFavorites();
std::wstring GetDownloadFolder();
std::vector<std::string> ReadEntryListByName(const wchar_t* fileName);
std::string ExtractUrlField(const std::string& entry);

void HandleWebMessage(const std::wstring& json)
{
  // sehr simples Parsen (kein JSON-Lib nötig): wir suchen "url":"..."
  const std::string s = Narrow(json);
  auto findValue = [&](const std::string& key) -> std::string {
    std::string needle = "\"" + key + "\":\"";
    auto p = s.find(needle);
    if (p == std::string::npos) return {};
    p += needle.size();
    auto end = s.find('"', p);
    if (end == std::string::npos) return {};
    return s.substr(p, end - p);
  };

  const std::string type = findValue("type");
  if (type == "block")
  {
    const std::string url  = findValue("url");
    const std::string host = HostFromUrl(url);
    if (!host.empty())
      AddBlockedDomain(host);
  }
  // ---------------------------------------------------------------
  // EasyTV-Bridge: Aktionen, die das easytv_menu.js (userdata) per
  // window.chrome.webview.postMessage ausloesen kann. Das Menue selbst
  // ist reines HTML/JS und OHNE Neukompilieren aenderbar.
  // ---------------------------------------------------------------
  else if (type == "fav")            // aktuelle Seite zu Favoriten
  {
    AddCurrentUrlToFavorites();
  }
  else if (type == "opendownloads")  // Download-Ordner im Explorer
  {
    const std::wstring dl = GetDownloadFolder();
    if (!dl.empty())
      ShellExecuteW(nullptr, L"open", dl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  }
  else if (type == "fullscreen")
  {
    if (t_hWnd)
      ToggleFullscreen(t_hWnd);
  }
  else if (type == "zoomin")   { ChangeZoom(+0.1); }
  else if (type == "zoomout")  { ChangeZoom(-0.1); }
  else if (type == "zoomreset"){ ResetZoom(); }
  else if (type == "back")     { if (t_webview) t_webview->GoBack(); }
  else if (type == "forward")  { if (t_webview) t_webview->GoForward(); }
  else if (type == "reload")   { if (t_webview) t_webview->Reload(); }
  else if (type == "close")
  {
    if (t_hWnd)
      PostMessageW(t_hWnd, WM_CLOSE, 0, 0);
  }
  else if (type == "navigate")       // beliebige URL laden
  {
    const std::string url = findValue("url");
    if (!url.empty() && t_webview &&
        (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0))
      t_webview->Navigate(Widen(url).c_str());
  }
  else if (type == "getfavs" || type == "gethistory")
  {
    // Liste als JSON zurueck an die Seite schicken. JS empfaengt sie ueber
    // window.chrome.webview.addEventListener('message', ...)
    const bool favs = (type == "getfavs");
    const std::vector<std::string> entries =
        ReadEntryListByName(favs ? L"easytv_web_favs.json"
                                 : L"easytv_web_history.json");
    // urls: nur die URLs (kompatibel zum bisherigen easytv_menu.js)
    // items: die vollen Objekte mit title/favicon
    std::string out = std::string("{\"type\":\"") + (favs ? "favs" : "history") +
                      "\",\"urls\":[";
    for (size_t i = 0; i < entries.size(); ++i)
    {
      const std::string url = ExtractUrlField(entries[i]);
      out += '"';
      for (char c : url)
      {
        if (c == '"' || c == '\\')
          out += '\\';
        out += c;
      }
      out += '"';
      if (i + 1 < entries.size())
        out += ',';
    }
    out += "],\"items\":[";
    for (size_t i = 0; i < entries.size(); ++i)
    {
      out += entries[i];
      if (i + 1 < entries.size())
        out += ',';
    }
    out += "]}";
    if (t_webview)
      t_webview->PostWebMessageAsString(Widen(out).c_str());
  }
}

// ------------------------------------------------------------------
// WebResourceRequested-Handler: blockt Requests auf gelistete Domains
// ------------------------------------------------------------------
HRESULT OnWebResourceRequested(ICoreWebView2* /*sender*/,
                               ICoreWebView2WebResourceRequestedEventArgs* args)
{
  ComPtr<ICoreWebView2WebResourceRequest> request;
  if (FAILED(args->get_Request(&request)) || !request)
    return S_OK;

  LPWSTR uri = nullptr;
  if (SUCCEEDED(request->get_Uri(&uri)) && uri)
  {
    const std::string host = HostFromUrl(Narrow(uri));
    CoTaskMemFree(uri);

    if (IsBlocked(host))
    {
      // Request mit leerer 403-Antwort beantworten -> Werbung lädt nicht.
      // (Wird put_Response nicht aufgerufen, läuft der Request normal weiter.)
      if (t_environment)
      {
        ComPtr<ICoreWebView2WebResourceResponse> response;
        if (SUCCEEDED(t_environment->CreateWebResourceResponse(
                nullptr, 403, L"Blocked", L"", &response)) &&
            response)
        {
          args->put_Response(response.Get());
        }
      }
    }
  }
  return S_OK;
}

// ------------------------------------------------------------------
// EasyTV: Web-Favoriten & Verlauf
// Schreibt in DIESELBEN JSON-Dateien, die das Kodi-Addon (easy.py)
// liest: <exe>\\userdata\\easytv_web_favs.json bzw.
// easytv_web_history.json. Dadurch sind Browser, Kodi-Menue und
// Hauptmenue-Widget immer synchron. (Portable-Modus ist in WinMain
// erzwungen, der Pfad ist daher zuverlaessig.)
// ------------------------------------------------------------------
std::mutex g_webListMutex; // schuetzt beide JSON-Dateien (mehrere Fenster!)

constexpr int WEB_HISTORY_MAX = 50; // muss zu easy.py passen

std::wstring GetUserDataDir()
{
  wchar_t exePath[MAX_PATH]{};
  if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
    return L"";

  std::wstring dir(exePath);
  size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos)
    dir = dir.substr(0, slash);

  std::wstring ud = dir + L"\\userdata";
  CreateDirectoryW(ud.c_str(), nullptr);
  return ud;
}

// JSON-Array von Strings lesen (kompatibel zu json.dump aus easy.py)
std::vector<std::string> ReadUrlList(const std::wstring& path)
{
  std::vector<std::string> urls;

  HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return urls;

  std::string content;
  char buf[4096];
  DWORD read = 0;
  while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
    content.append(buf, read);
  CloseHandle(hFile);

  // simple Extraktion aller "..."-Strings (URLs enthalten keine rohen
  // Anfuehrungszeichen; easy.py escaped mit \" falls doch)
  std::string cur;
  bool inStr = false, esc = false;
  for (char c : content)
  {
    if (!inStr)
    {
      if (c == '"') { inStr = true; cur.clear(); }
      continue;
    }
    if (esc) { cur += c; esc = false; continue; }
    if (c == '\\') { esc = true; continue; }
    if (c == '"') { inStr = false; if (!cur.empty()) urls.push_back(cur); continue; }
    cur += c;
  }
  return urls;
}

// Favicon-URL aus Domain ableiten (https://domain/favicon.ico)
std::string FaviconUrl(const std::string& url)
{
  std::string host = HostFromUrl(url);
  if (host.empty()) return "";
  // Protokoll erhalten
  std::string scheme = url.rfind("https", 0) == 0 ? "https" : "http";
  return scheme + "://" + host + "/favicon.ico";
}

// JSON-String escapen (fuer Schreiben in Objekte)
std::string JsonEscape(const std::string& s)
{
  std::string out;
  for (char c : s)
  {
    if      (c == '"')  out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else                 out += c;
  }
  return out;
}

// Ein Eintrag als JSON-Objekt: {"url":"...","title":"...","favicon":"..."}
std::string MakeEntry(const std::string& url,
                      const std::string& title,
                      const std::string& favicon)
{
  return std::string("{")
    + "\"url\":\"" + JsonEscape(url) + "\","
    + "\"title\":\"" + JsonEscape(title.empty() ? HostFromUrl(url) : title) + "\","
    + "\"favicon\":\"" + JsonEscape(favicon.empty() ? FaviconUrl(url) : favicon) + "\"" +
    "}";
}

// ------------------------------------------------------------------
// Liest die JSON-Datei als Liste von Objekt-Strings ("{...}", "{...}").
// Faellt bei alten Dateien (reine URL-Strings) automatisch auf das
// alte Format zurueck und wandelt die Eintraege in Objekte um.
// ------------------------------------------------------------------
std::vector<std::string> ReadEntryList(const std::wstring& path)
{
  std::vector<std::string> entries;

  HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return entries;

  std::string content;
  char buf[4096];
  DWORD read = 0;
  while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
    content.append(buf, read);
  CloseHandle(hFile);

  // Top-Level-Objekte { ... } herausschneiden (String-/Escape-sicher)
  size_t i = 0;
  while (i < content.size())
  {
    if (content[i] == '{')
    {
      int depth = 0;
      bool inStr = false, esc = false;
      size_t j = i;
      for (; j < content.size(); ++j)
      {
        char c = content[j];
        if (inStr)
        {
          if (esc)            esc = false;
          else if (c == '\\') esc = true;
          else if (c == '"')  inStr = false;
        }
        else
        {
          if      (c == '"') inStr = true;
          else if (c == '{') depth++;
          else if (c == '}')
          {
            if (--depth == 0) { ++j; break; }
          }
        }
      }
      entries.push_back(content.substr(i, j - i));
      i = j;
    }
    else
      ++i;
  }

  // Fallback altes Format: keine Objekte -> reine URL-Strings einsammeln
  if (entries.empty())
  {
    std::string cur;
    bool inStr = false, esc = false;
    for (char c : content)
    {
      if (!inStr)
      {
        if (c == '"') { inStr = true; cur.clear(); }
        continue;
      }
      if (esc) { cur += c; esc = false; continue; }
      if (c == '\\') { esc = true; continue; }
      if (c == '"')
      {
        inStr = false;
        if (!cur.empty() && cur.rfind("http", 0) == 0)
          entries.push_back(MakeEntry(cur, "", ""));
        continue;
      }
      cur += c;
    }
  }
  return entries;
}

// Schreibt Eintraege als JSON-Array von Objekten
// entries: jeder Eintrag ist bereits ein JSON-Objekt-String aus MakeEntry()
void WriteEntryList(const std::wstring& path, const std::vector<std::string>& entries)
{
  std::string out = "[";
  for (size_t i = 0; i < entries.size(); ++i)
  {
    out += "\n  " + entries[i];
    if (i + 1 < entries.size())
      out += ",";
  }
  out += entries.empty() ? "]" : "\n]";

  HANDLE hFile = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
    return;
  DWORD written = 0;
  WriteFile(hFile, out.c_str(), (DWORD)out.size(), &written, nullptr);
  CloseHandle(hFile);
}

// URL vorne in Liste einfuegen (Duplikate entfernen), optional begrenzen.
// Rueckgabe: false wenn URL bereits ganz vorne stand (nichts zu tun)
// Beliebiges String-Feld aus einem JSON-Objekt-String lesen (mit Unescape)
std::string ExtractJsonField(const std::string& entry, const char* key)
{
  const std::string needle = std::string("\"") + key + "\":\"";
  auto p = entry.find(needle);
  if (p == std::string::npos)
    return {};
  p += needle.size();

  std::string out;
  bool esc = false;
  for (; p < entry.size(); ++p)
  {
    const char c = entry[p];
    if (esc)
    {
      if      (c == 'n') out += '\n';
      else if (c == 'r') out += '\r';
      else if (c == 't') out += '\t';
      else               out += c; // \" und \\ etc.
      esc = false;
      continue;
    }
    if (c == '\\') { esc = true; continue; }
    if (c == '"')  break;
    out += c;
  }
  return out;
}

// URL-Feld lesen (Fallback: Eintrag ist eine pure URL im alten Format)
std::string ExtractUrlField(const std::string& entry)
{
  std::string url = ExtractJsonField(entry, "url");
  return url.empty() ? entry : url;
}

bool AddEntryToList(const wchar_t* fileName,
                    const std::string& url,
                    const std::string& title,
                    const std::string& favicon,
                    int maxEntries)
{
  if (url.empty())
    return false;

  std::lock_guard<std::mutex> lock(g_webListMutex);

  const std::wstring path = GetUserDataDir() + L"\\" + fileName;
  std::vector<std::string> entries = ReadEntryList(path);

  // Duplikat per URL entfernen
  entries.erase(
    std::remove_if(entries.begin(), entries.end(),
      [&url](const std::string& e){ return ExtractUrlField(e) == url; }),
    entries.end());

  entries.insert(entries.begin(), MakeEntry(url, title, favicon));
  if (maxEntries > 0 && (int)entries.size() > maxEntries)
    entries.resize(maxEntries);

  WriteEntryList(path, entries);
  return true;
}

// Rückwärtskompatibel: AddUrlToList ohne Metadaten
bool AddUrlToList(const wchar_t* fileName, const std::string& url, int maxEntries)
{
  return AddEntryToList(fileName, url, "", "", maxEntries);
}

// Aktuelle URL + Titel des WebView holen (leer bei about:blank etc.)
struct PageInfo { std::string url, title; };

PageInfo GetCurrentPageInfo()
{
  PageInfo info;
  if (!t_webview)
    return info;

  LPWSTR uri = nullptr;
  if (SUCCEEDED(t_webview->get_Source(&uri)) && uri)
  {
    info.url = Narrow(uri);
    CoTaskMemFree(uri);
  }
  if (info.url.rfind("http", 0) != 0)
  {
    info.url.clear();
    return info;
  }

  LPWSTR doc = nullptr;
  if (SUCCEEDED(t_webview->get_DocumentTitle(&doc)) && doc)
  {
    info.title = Narrow(doc);
    CoTaskMemFree(doc);
  }
  return info;
}

// Rückwärtskompatibel: alte GetCurrentUrl()-Aufrufe
std::string GetCurrentUrl()
{
  return GetCurrentPageInfo().url;
}

// Kleine Einblendung unten rechts im Browser (verschwindet von selbst)
void ShowToast(const wchar_t* text)
{
  std::wstring js =
      L"(function(){"
      L"var d=document.createElement('div');"
      L"d.textContent='";
  js += text;
  js += L"';"
      L"d.style.cssText='position:fixed;bottom:24px;right:24px;z-index:2147483647;"
      L"background:rgba(20,20,20,0.92);color:#fff;padding:10px 18px;"
      L"border-radius:6px;font:14px sans-serif;box-shadow:0 2px 12px rgba(0,0,0,0.5);';"
      L"document.body.appendChild(d);"
      L"setTimeout(function(){d.remove();},2200);"
      L"})();";
  RunScript(js.c_str());
}

void AddCurrentUrlToFavorites()
{
  const PageInfo pi = GetCurrentPageInfo();
  if (pi.url.empty())
    return;
  if (AddEntryToList(L"easytv_web_favs.json", pi.url, pi.title, FaviconUrl(pi.url), 0))
    ShowToast(L"\u2605 Zu EasyTV-Favoriten hinzugef\u00fcgt");
  else
    ShowToast(L"Bereits in den Favoriten");
}

void AddCurrentUrlToHistory()
{
  const PageInfo pi = GetCurrentPageInfo();
  if (pi.url.empty())
    return;
  AddEntryToList(L"easytv_web_history.json", pi.url, pi.title, FaviconUrl(pi.url), WEB_HISTORY_MAX);
}

// ------------------------------------------------------------------
// Kodi-JSON-RPC (lokaler Webserver). Damit koennen wir Kodis Player von
// hier aus ansteuern, obwohl das Browser-Fenster (WebView2) technisch
// komplett getrennt von Kodis Player-Engine laeuft - beide stecken zwar
// im selben Prozess, teilen sich aber keine Objekte. Der Webserver ist
// die einzige saubere Bruecke von aussen.
// Voraussetzung: Einstellungen > Dienste > Webserver in EasyTV aktiviert
// (Standardport 8080, kein Passwort). Ohne das schlaegt der Aufruf fehl
// und der Nutzer bekommt eine Meldung mit der Anleitung.
// ------------------------------------------------------------------
constexpr wchar_t KODI_RPC_HOST[] = L"127.0.0.1";
constexpr INTERNET_PORT KODI_RPC_PORT = 8080;
constexpr wchar_t KODI_RPC_PATH[] = L"/jsonrpc";

bool KodiJsonRpc(const std::string& body)
{
  bool ok = false;

  HINTERNET hSession = WinHttpOpen(L"EasyTV-Player/1.0",
                                   WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession) return false;

  WinHttpSetTimeouts(hSession, 3000, 3000, 3000, 5000);

  HINTERNET hConnect = WinHttpConnect(hSession, KODI_RPC_HOST, KODI_RPC_PORT, 0);
  if (hConnect)
  {
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", KODI_RPC_PATH, nullptr,
                                            WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (hRequest)
    {
      WinHttpAddRequestHeaders(hRequest, L"Content-Type: application/json",
                               (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

      if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             (LPVOID)body.c_str(), (DWORD)body.size(),
                             (DWORD)body.size(), 0) &&
          WinHttpReceiveResponse(hRequest, nullptr))
      {
        DWORD status = 0, size = sizeof(status);
        WinHttpQueryHeaders(hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        ok = (status == 200);
      }
      WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
  }
  WinHttpCloseHandle(hSession);
  return ok;
}

// Spielt eine oder mehrere URLs direkt in EasyTV ab: Kodis Video-Playlist
// (playlistid 1) leeren, URLs einfuegen, abspielen.
void PlayUrlsInEasyTV(const std::vector<std::wstring>& urls)
{
  if (urls.empty())
    return;

  if (!KodiJsonRpc(
      R"({"jsonrpc":"2.0","method":"Playlist.Clear","params":{"playlistid":1},"id":1})"))
  {
    MessageBoxW(t_hWnd,
        L"EasyTV konnte den Stream nicht abspielen.\n\n"
        L"Der Kodi-Webserver ist nicht erreichbar (127.0.0.1:8080).\n"
        L"Bitte aktiviere ihn unter Einstellungen > Dienste > Webserver.",
        L"EasyTV", MB_ICONWARNING | MB_OK | MB_TOPMOST);
    return;
  }

  for (const auto& u : urls)
  {
    const std::string body =
        std::string("{\"jsonrpc\":\"2.0\",\"method\":\"Playlist.Add\",")
      + "\"params\":{\"playlistid\":1,\"item\":{\"file\":\"" +
        JsonEscape(Narrow(u)) + "\"}},\"id\":1}";
    KodiJsonRpc(body);
  }

  KodiJsonRpc(
      R"({"jsonrpc":"2.0","method":"Player.Open","params":{"item":{"playlistid":1,"position":0}},"id":1})");

  ShowToast(urls.size() == 1 ? L"\u25b6 Wird in EasyTV abgespielt"
                              : L"\u25b6 Playlist wird in EasyTV abgespielt");
}

// Fuegt URLs zur "Spaeter ansehen"-Playlist hinzu - eigene JSON-Datei,
// gleiches Format wie die Favoriten (MakeEntry/AddEntryToList), nur eigener
// Dateiname. Die eigentliche Playlist-Verwaltung/-Anzeige im Skin kommt
// noch, das Format ist bewusst kompatibel zu den vorhandenen Lese-/
// Schreibfunktionen.
void AddUrlsToPlaylist(const std::vector<std::wstring>& urls)
{
  int added = 0;
  for (const auto& u : urls)
  {
    const std::string url = Narrow(u);
    if (AddEntryToList(L"easytv_playlist.json", url, "", FaviconUrl(url), 0))
      ++added;
  }

  if (added == 0)
    ShowToast(L"Bereits in der Playlist");
  else if (added == 1)
    ShowToast(L"+ Zu \u201eSp\u00e4ter ansehen\u201c hinzugef\u00fcgt");
  else
    ShowToast((L"+ " + std::to_wstring(added) +
               L" URLs zu \u201eSp\u00e4ter ansehen\u201c hinzugef\u00fcgt").c_str());
}

// Objekt-Liste per Dateiname lesen (thread-sicher)
std::vector<std::string> ReadEntryListByName(const wchar_t* fileName)
{
  std::lock_guard<std::mutex> lock(g_webListMutex);
  return ReadEntryList(GetUserDataDir() + L"\\" + fileName);
}


// ------------------------------------------------------------------
// EasyTV: Benutzer-Menue-Script laden (userdata\\easytv_menu.js)
// Wird auf JEDER Seite injiziert. Damit laesst sich der Browser um
// Menues/Overlays erweitern, ohne neu zu kompilieren.
// ------------------------------------------------------------------
std::wstring LoadUserMenuScript()
{
  const std::wstring path = GetUserDataDir() + L"\\easytv_menu.js";

  HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hFile == INVALID_HANDLE_VALUE)
  {
    // DEBUG: einmal pro Programmstart anzeigen, WO gesucht wurde.
    // Wenn alles laeuft, kann dieser Block entfernt werden.
    static std::atomic<bool> shown{false};
    if (!shown.exchange(true))
    {
      std::wstring msg = L"easytv_menu.js nicht gefunden.\n\nGesucht unter:\n" + path;
      MessageBoxW(nullptr, msg.c_str(), L"EasyTV Debug", MB_OK | MB_ICONINFORMATION);
    }
    return {};
  }

  std::string content;
  char buf[4096];
  DWORD read = 0;
  while (ReadFile(hFile, buf, sizeof(buf), &read, nullptr) && read > 0)
    content.append(buf, read);
  CloseHandle(hFile);

  if (content.empty())
    return {};

  // UTF-16 LE (Notepad "Unicode"): BOM FF FE -> direkt als wchar uebernehmen
  if (content.size() >= 2 &&
      (unsigned char)content[0] == 0xFF && (unsigned char)content[1] == 0xFE)
  {
    return std::wstring(reinterpret_cast<const wchar_t*>(content.data() + 2),
                        (content.size() - 2) / sizeof(wchar_t));
  }

  // UTF-8 mit BOM: die 3 BOM-Bytes ueberspringen
  if (content.size() >= 3 &&
      (unsigned char)content[0] == 0xEF && (unsigned char)content[1] == 0xBB &&
      (unsigned char)content[2] == 0xBF)
  {
    content.erase(0, 3);
  }

  return Widen(content);
}

// ------------------------------------------------------------------
// Download-Ordner: "Downloads" neben der EXE (portabel)
// ------------------------------------------------------------------
std::wstring GetDownloadFolder()
{
  wchar_t exePath[MAX_PATH]{};
  if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
    return L"";

  // Dateinamen abschneiden -> Ordner der EXE
  std::wstring dir(exePath);
  size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos)
    dir = dir.substr(0, slash);

  std::wstring dlDir = dir + L"\\Downloads";
  CreateDirectoryW(dlDir.c_str(), nullptr); // legt an, falls nicht vorhanden
  return dlDir;
}

// ------------------------------------------------------------------
// Download-Handler: Zielpfad in den portablen Downloads-Ordner setzen
// ------------------------------------------------------------------
HRESULT OnDownloadStarting(ICoreWebView2DownloadStartingEventArgs* args)
{
  ComPtr<ICoreWebView2DownloadOperation> download;
  if (FAILED(args->get_DownloadOperation(&download)) || !download)
    return S_OK;

  const std::wstring dlFolder = GetDownloadFolder();
  if (dlFolder.empty())
    return S_OK;

  // Dateinamen des Downloads holen
  LPWSTR fileName = nullptr;
  std::wstring name;
  if (SUCCEEDED(download->get_ResultFilePath(&fileName)) && fileName)
  {
    // ResultFilePath ist der volle Standardpfad; nur den Dateinamen nehmen
    std::wstring full(fileName);
    CoTaskMemFree(fileName);
    size_t slash = full.find_last_of(L"\\/");
    name = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
  }

  if (name.empty())
    name = L"download";

  // Zielpfad = portabler Downloads-Ordner + Dateiname
  std::wstring target = dlFolder + L"\\" + name;
  args->put_ResultFilePath(target.c_str());

  // Standard-Download-UI von WebView2 anzeigen lassen (Fortschritt etc.)
  // (nichts weiter nötig - der Download läuft dann in den gesetzten Ordner)
  return S_OK;
}


// ------------------------------------------------------------------
// Eigene Eintraege im Rechtsklick-Menue (Adblock an/aus, Download-Ordner)
// ------------------------------------------------------------------
// Fischt http(s)://-URLs aus einem Text (markierter Text oder Linktext).
// Fuer den Kontextmenue-Punkt "Ausgewaehlte URL(s) in EasyTV oeffnen":
// der Nutzer markiert z.B. einen Absatz mit mehreren Links darin, und wir
// picken uns alles heraus, was wie eine URL aussieht.
std::vector<std::wstring> ExtractUrlsFromText(const std::wstring& text)
{
  std::vector<std::wstring> urls;
  size_t pos = 0;

  while (pos < text.size())
  {
    size_t startHttp  = text.find(L"http://", pos);
    size_t startHttps = text.find(L"https://", pos);
    size_t start = (startHttps != std::wstring::npos &&
                    (startHttp == std::wstring::npos || startHttps < startHttp))
                       ? startHttps
                       : startHttp;
    if (start == std::wstring::npos)
      break;

    size_t end = start;
    while (end < text.size() &&
           text[end] != L' '  && text[end] != L'\t' && text[end] != L'\r' &&
           text[end] != L'\n' && text[end] != L'"'  && text[end] != L'\'' &&
           text[end] != L'<'  && text[end] != L'>')
      ++end;

    std::wstring url = text.substr(start, end - start);

    // Satzzeichen am Ende abschneiden - haeufig bei markiertem Fliesstext
    // ("...schau mal auf https://easy-tv.org." -> Punkt gehoert nicht zur URL)
    while (!url.empty() &&
           (url.back() == L'.' || url.back() == L',' ||
            url.back() == L')' || url.back() == L';'))
      url.pop_back();

    if (url.size() > 8) // mehr als nur das Schema
      urls.push_back(url);

    pos = end;
  }

  return urls;
}

HRESULT OnContextMenuRequested(ICoreWebView2* /*sender*/,
                               ICoreWebView2ContextMenuRequestedEventArgs* args)
{
  if (!t_environment)
    return S_OK;

  ComPtr<ICoreWebView2Environment9> env9;
  if (FAILED(t_environment.As(&env9)) || !env9)
    return S_OK;

  ComPtr<ICoreWebView2ContextMenuItemCollection> items;
  if (FAILED(args->get_MenuItems(&items)) || !items)
    return S_OK;

  UINT32 count = 0;
  items->get_Count(&count);

  // Markierten Text bzw. Link-Ziel nach URLs durchsuchen, fuer den
  // "In EasyTV oeffnen"-Eintrag weiter unten. Link-URL hat Vorrang vor
  // markiertem Text (eindeutiger Fall: Rechtsklick direkt auf einen Link).
  std::vector<std::wstring> ctxUrls;
  ComPtr<ICoreWebView2ContextMenuTarget> ctxTarget;
  if (SUCCEEDED(args->get_ContextMenuTarget(&ctxTarget)) && ctxTarget)
  {
    BOOL hasLink = FALSE;
    if (SUCCEEDED(ctxTarget->get_HasLinkUri(&hasLink)) && hasLink)
    {
      LPWSTR linkUri = nullptr;
      if (SUCCEEDED(ctxTarget->get_LinkUri(&linkUri)) && linkUri)
      {
        ctxUrls = ExtractUrlsFromText(linkUri);
        CoTaskMemFree(linkUri);
      }
    }

    if (ctxUrls.empty())
    {
      BOOL hasSelection = FALSE;
      if (SUCCEEDED(ctxTarget->get_HasSelection(&hasSelection)) && hasSelection)
      {
        LPWSTR selText = nullptr;
        if (SUCCEEDED(ctxTarget->get_SelectionText(&selText)) && selText)
        {
          ctxUrls = ExtractUrlsFromText(selText);
          CoTaskMemFree(selText);
        }
      }
    }
  }

  // Hilfsfunktion: einen anklickbaren Menuepunkt erstellen und ans Ende haengen.
  // 'action' ist die Funktion, die beim Klick ausgefuehrt wird.
  auto addItem = [&](const std::wstring& label, int action)
  {
    ComPtr<ICoreWebView2ContextMenuItem> item;
    if (SUCCEEDED(env9->CreateContextMenuItem(
            label.c_str(), nullptr,
            COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, &item)) &&
        item)
    {
      // Klick-Handler (CommandId wird von WebView2 automatisch vergeben,
      // wir setzen sie NICHT selbst)
      EventRegistrationToken t;
      item->add_CustomItemSelected(
          Callback<ICoreWebView2CustomItemSelectedEventHandler>(
              [action](ICoreWebView2ContextMenuItem*, IUnknown*) -> HRESULT
              {
                switch (action)
                {
                  case 1003: // Download-Ordner im Explorer oeffnen
                  {
                    const std::wstring dl = GetDownloadFolder();
                    if (!dl.empty())
                      ShellExecuteW(nullptr, L"open", dl.c_str(), nullptr,
                                    nullptr, SW_SHOWNORMAL);
                    break;
                  }
                }
                return S_OK;
              })
              .Get(),
          &t);

      items->InsertValueAtIndex(count, item.Get());
      ++count;
    }
  };

  // Trenner + eigene Eintraege (Zustand im Label sichtbar)
  {
    ComPtr<ICoreWebView2ContextMenuItem> sep;
    if (SUCCEEDED(env9->CreateContextMenuItem(
            L"", nullptr, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SEPARATOR, &sep)) &&
        sep)
    {
      items->InsertValueAtIndex(count, sep.Get());
      ++count;
    }
  }

  addItem(L"Download-Ordner \u00f6ffnen", 1003);

  // Zwei eigene Eintraege statt addItem(): brauchen die gefundenen URLs als
  // Nutzdaten im Klick-Handler, nicht nur eine Action-ID.
  if (!ctxUrls.empty())
  {
    auto addUrlItem = [&](const std::wstring& label, auto onClick)
    {
      ComPtr<ICoreWebView2ContextMenuItem> item;
      if (SUCCEEDED(env9->CreateContextMenuItem(
              label.c_str(), nullptr,
              COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, &item)) &&
          item)
      {
        EventRegistrationToken t;
        item->add_CustomItemSelected(
            Callback<ICoreWebView2CustomItemSelectedEventHandler>(
                [onClick](ICoreWebView2ContextMenuItem*, IUnknown*) -> HRESULT
                {
                  onClick();
                  return S_OK;
                })
                .Get(),
            &t);

        items->InsertValueAtIndex(count, item.Get());
        ++count;
      }
    };

    const std::wstring playLabel = (ctxUrls.size() == 1)
        ? L"In EasyTV abspielen"
        : L"Als Playlist in EasyTV abspielen (" +
          std::to_wstring(ctxUrls.size()) + L")";

    const std::wstring saveLabel = (ctxUrls.size() == 1)
        ? L"Zu \u201eSp\u00e4ter ansehen\u201c hinzuf\u00fcgen"
        : L"Zu \u201eSp\u00e4ter ansehen\u201c hinzuf\u00fcgen (" +
          std::to_wstring(ctxUrls.size()) + L")";

    addUrlItem(playLabel, [urls = ctxUrls]() { PlayUrlsInEasyTV(urls); });
    addUrlItem(saveLabel, [urls = ctxUrls]() { AddUrlsToPlaylist(urls); });
  }

  return S_OK;
}


// ------------------------------------------------------------------
// Toolbar: Implementierung
// ------------------------------------------------------------------

// Enter in der Adresszeile abfangen (Subclass des Edit-Controls)
LRESULT CALLBACK UrlEditProc(HWND hEdit, UINT msg, WPARAM wParam, LPARAM lParam,
                             UINT_PTR /*id*/, DWORD_PTR /*data*/)
{
  if (msg == WM_KEYDOWN && wParam == VK_RETURN)
  {
    NavigateFromUrlBar();
    return 0;
  }
  if (msg == WM_CHAR && wParam == VK_RETURN)
    return 0; // "Ding"-Sound unterdruecken
  if (msg == WM_KEYDOWN && wParam == VK_ESCAPE)
  {
    // Eingabe verwerfen: aktuelle URL wiederherstellen, Fokus zurueck
    UpdateToolbarState();
    if (t_controller)
      t_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    return 0;
  }
  return DefSubclassProc(hEdit, msg, wParam, lParam);
}

void CreateToolbar(HWND hWnd)
{
  const HINSTANCE hInst = GetModuleHandleW(nullptr);

  t_tbFont = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  t_tbSymFont = CreateFontW(-17, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI Symbol");

  auto mkBtn = [&](int id, const wchar_t* symbol, const wchar_t* tip) -> HWND
  {
    HWND b = CreateWindowExW(0, L"BUTTON", symbol,
                             WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | BS_CENTER | BS_VCENTER,
                             0, 0, TB_BTN, TB_BTN,
                             hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                             hInst, nullptr);
    SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(t_tbSymFont), TRUE);
    (void)tip; // Tooltips spaeter
    return b;
  };

  t_tbBack   = mkBtn(IDC_TB_BACK,      L"\u25C2", L"Zurueck");        // ◂
  t_tbFwd    = mkBtn(IDC_TB_FWD,       L"\u25B8", L"Vor");            // ▸
  t_tbReload = mkBtn(IDC_TB_RELOAD,    L"\u27F3", L"Neu laden");      // ⟳
  t_tbHome   = mkBtn(IDC_TB_HOME,      L"\u2302", L"Startseite");     // ⌂
  t_tbFav    = mkBtn(IDC_TB_FAV,       L"\u2606", L"Favorit");        // ☆
  t_tbDl     = mkBtn(IDC_TB_DOWNLOADS, L"\u2B07", L"Downloads");      // ⬇
  t_tbMenu   = mkBtn(IDC_TB_MENU,      L"\u22EE", L"Menue");          // ⋮

  t_tbUrl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                            0, 0, 100, 26,
                            hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TB_URL)),
                            hInst, nullptr);
  SendMessageW(t_tbUrl, WM_SETFONT, reinterpret_cast<WPARAM>(t_tbFont), TRUE);
  SendMessageW(t_tbUrl, EM_SETCUEBANNER, TRUE,
               reinterpret_cast<LPARAM>(L"Adresse eingeben oder suchen \u2026"));
  SetWindowSubclass(t_tbUrl, UrlEditProc, 1, 0);

  EnableWindow(t_tbBack, FALSE);
  EnableWindow(t_tbFwd, FALSE);

  LayoutToolbar(hWnd);
}

void LayoutToolbar(HWND hWnd)
{
  if (!t_tbUrl)
    return;

  RECT rc;
  GetClientRect(hWnd, &rc);

  const int y = (TOOLBAR_HEIGHT - TB_BTN) / 2;
  int x = TB_PAD;

  auto place = [&](HWND h)
  {
    MoveWindow(h, x, y, TB_BTN, TB_BTN, TRUE);
    x += TB_BTN + TB_PAD;
  };
  place(t_tbBack);
  place(t_tbFwd);
  place(t_tbReload);
  place(t_tbHome);

  // rechte Seite: [Fav] [Downloads] [Menue]
  const int menuX = rc.right - TB_PAD - TB_BTN;
  const int dlX   = menuX - TB_PAD - TB_BTN;
  const int favX  = dlX - TB_PAD - TB_BTN;
  MoveWindow(t_tbMenu, menuX, y, TB_BTN, TB_BTN, TRUE);
  MoveWindow(t_tbDl,   dlX,   y, TB_BTN, TB_BTN, TRUE);
  MoveWindow(t_tbFav,  favX,  y, TB_BTN, TB_BTN, TRUE);

  // Adresszeile fuellt die Mitte
  const int editH = 26;
  const int editY = (TOOLBAR_HEIGHT - editH) / 2;
  const int editX = x + 2;
  const int editW = favX - TB_PAD - editX;
  if (editW > 40)
    MoveWindow(t_tbUrl, editX, editY, editW, editH, TRUE);
}

void ShowToolbar(bool show)
{
  const int cmd = show ? SW_SHOW : SW_HIDE;
  HWND controls[] = {t_tbBack, t_tbFwd, t_tbReload, t_tbHome,
                     t_tbUrl, t_tbFav, t_tbDl, t_tbMenu};
  for (HWND h : controls)
    if (h)
      ShowWindow(h, cmd);
}

// Adresszeile, Zurueck/Vor-Buttons und Favoriten-Stern aktualisieren
void UpdateToolbarState()
{
  if (!t_webview)
    return;

  const PageInfo pi = GetCurrentPageInfo();

  // URL nur setzen, wenn der Nutzer gerade NICHT darin tippt
  if (t_tbUrl && GetFocus() != t_tbUrl)
    SetWindowTextW(t_tbUrl, Widen(pi.url).c_str());

  BOOL can = FALSE;
  if (t_tbBack && SUCCEEDED(t_webview->get_CanGoBack(&can)))
    EnableWindow(t_tbBack, can);
  can = FALSE;
  if (t_tbFwd && SUCCEEDED(t_webview->get_CanGoForward(&can)))
    EnableWindow(t_tbFwd, can);

  // Stern gefuellt, wenn die aktuelle Seite in den Favoriten ist
  if (t_tbFav)
  {
    bool inFavs = false;
    if (!pi.url.empty())
    {
      for (const std::string& e : ReadEntryListByName(L"easytv_web_favs.json"))
      {
        if (ExtractUrlField(e) == pi.url)
        {
          inFavs = true;
          break;
        }
      }
    }
    SetWindowTextW(t_tbFav, inFavs ? L"\u2605" : L"\u2606");
  }
}

// Eingabe aus der Adresszeile verarbeiten: URL laden oder Google-Suche
void NavigateFromUrlBar()
{
  if (!t_tbUrl || !t_webview)
    return;

  wchar_t buf[2048]{};
  GetWindowTextW(t_tbUrl, buf, 2048);
  std::string input = Narrow(buf);

  // trimmen
  while (!input.empty() && (input.front() == ' ' || input.front() == '\t'))
    input.erase(input.begin());
  while (!input.empty() && (input.back() == ' ' || input.back() == '\t' ||
                            input.back() == '\r' || input.back() == '\n'))
    input.pop_back();
  if (input.empty())
    return;

  const bool hasScheme = input.rfind("http://", 0) == 0 ||
                         input.rfind("https://", 0) == 0;
  const bool looksLikeUrl =
      hasScheme ||
      (input.find(' ') == std::string::npos && input.find('.') != std::string::npos);

  std::string target;
  if (looksLikeUrl)
  {
    target = hasScheme ? input : ("https://" + input);
  }
  else
  {
    // wie Chrome: alles andere -> Google-Suche
    std::string q;
    for (char c : input)
    {
      if (c == ' ')
        q += '+';
      else if (c == '&')
        q += "%26";
      else if (c == '#')
        q += "%23";
      else if (c == '+')
        q += "%2B";
      else
        q += c;
    }
    target = "https://www.google.com/search?q=" + q;
  }

  t_webview->Navigate(Widen(target).c_str());
  if (t_controller)
    t_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

// ------------------------------------------------------------------
// Kleiner Eingabedialog (in-memory Template, ohne .rc-Datei)
// Rueckgabe: true wenn OK gedrueckt; Text landet in outText.
// ------------------------------------------------------------------
struct PromptState
{
  const wchar_t* title;
  const wchar_t* defaultText;
  std::wstring   result;
};

static INT_PTR CALLBACK PromptDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
  static thread_local PromptState* st = nullptr;
  switch (msg)
  {
    case WM_INITDIALOG:
      st = reinterpret_cast<PromptState*>(lParam);
      SetWindowTextW(hDlg, st->title);
      SetDlgItemTextW(hDlg, 1001, st->defaultText);
      SendDlgItemMessageW(hDlg, 1001, EM_SETSEL, 0, -1);
      SetFocus(GetDlgItem(hDlg, 1001));
      return FALSE;
    case WM_COMMAND:
      if (LOWORD(wParam) == IDOK)
      {
        wchar_t buf[2048]{};
        GetDlgItemTextW(hDlg, 1001, buf, 2048);
        st->result = buf;
        EndDialog(hDlg, IDOK);
        return TRUE;
      }
      if (LOWORD(wParam) == IDCANCEL)
      {
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
      }
      break;
  }
  return FALSE;
}

bool PromptForText(HWND hOwner, const wchar_t* title,
                   const wchar_t* defaultText, std::wstring& outText)
{
  // In-Memory-Dialogtemplate (DLGTEMPLATE + 3 Items), alles DWORD-aligned
  #pragma pack(push, 4)
  struct DlgHeader { DLGTEMPLATE dlg; WORD menu, cls; WORD title[1]; };
  #pragma pack(pop)

  std::vector<BYTE> buf(1024, 0);
  auto* dlg = reinterpret_cast<DLGTEMPLATE*>(buf.data());
  dlg->style = DS_MODALFRAME | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU;
  dlg->cdit  = 3;
  dlg->x = 0; dlg->y = 0; dlg->cx = 260; dlg->cy = 60;

  BYTE* p = buf.data() + sizeof(DLGTEMPLATE);
  auto writeW = [&](WORD w) { memcpy(p, &w, 2); p += 2; };
  auto writeS = [&](const wchar_t* s)
  {
    const size_t len = wcslen(s) + 1;
    memcpy(p, s, len * 2);
    p += len * 2;
  };
  auto align4 = [&]() { while ((p - buf.data()) % 4) *p++ = 0; };

  writeW(0);            // kein Menue
  writeW(0);            // Standard-Fensterklasse
  writeS(L"");          // Titel (setzen wir in WM_INITDIALOG)
  writeW(9);            // Font-Groesse
  writeS(L"Segoe UI");  // Font

  auto addItem = [&](DWORD style, short x, short y, short cx, short cy,
                     WORD id, WORD cls, const wchar_t* text)
  {
    align4();
    auto* it = reinterpret_cast<DLGITEMTEMPLATE*>(p);
    it->style = style | WS_CHILD | WS_VISIBLE;
    it->x = x; it->y = y; it->cx = cx; it->cy = cy;
    it->id = id;
    p += sizeof(DLGITEMTEMPLATE);
    writeW(0xFFFF); writeW(cls);   // 0x0080 Button, 0x0081 Edit
    writeS(text);
    writeW(0);                      // keine Extra-Daten
  };

  addItem(ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 8, 8, 244, 13, 1001, 0x0081, L"");
  addItem(BS_DEFPUSHBUTTON | WS_TABSTOP, 146, 38, 50, 14, IDOK,     0x0080, L"OK");
  addItem(BS_PUSHBUTTON | WS_TABSTOP,    202, 38, 50, 14, IDCANCEL, 0x0080, L"Abbrechen");

  PromptState st{title, defaultText, L""};
  const INT_PTR rc = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dlg, hOwner,
                                             PromptDlgProc,
                                             reinterpret_cast<LPARAM>(&st));
  if (rc != IDOK)
    return false;
  outText = st.result;
  return true;
}

// ------------------------------------------------------------------
// 3-Punkte-Menue der Toolbar
//   Favoriten- und Verlaufs-Eintraege bekommen dynamische IDs:
//   Favoriten 3100-3149, Verlauf 3200-3249 (je max. 50)
// ------------------------------------------------------------------
constexpr int MENU_ID_ZOOM_IN    = 3001;
constexpr int MENU_ID_ZOOM_OUT   = 3002;
constexpr int MENU_ID_ZOOM_RESET = 3003;
constexpr int MENU_ID_FULLSCREEN = 3010;
constexpr int MENU_ID_AB_LOAD_SERVER = 3021; // Standardliste vom EasyTV-Server
constexpr int MENU_ID_AB_LOAD_URL    = 3022; // Liste von eigener URL
constexpr int MENU_ID_AB_PICK        = 3023; // Klick-zum-Blocken scharf schalten
constexpr int MENU_ID_AB_DOM_BASE    = 3300; // eigene Domains (max 50)
constexpr int MENU_ID_DOWNLOADS  = 3030;
constexpr int MENU_ID_CLOSE      = 3040;
constexpr int MENU_ID_FAV_BASE   = 3100;
constexpr int MENU_ID_HIST_BASE  = 3200;
constexpr int MENU_MAX_ENTRIES   = 50;

// Titel fuers Menue aufbereiten (kuerzen, & escapen)
static std::wstring MenuLabel(const std::string& entry)
{
  std::string title = ExtractJsonField(entry, "title");
  if (title.empty())
    title = ExtractUrlField(entry);
  std::wstring w = Widen(title);
  if (w.size() > 48)
  {
    w.resize(47);
    w += L'\u2026'; // …
  }
  // '&' wuerde im Menue als Unterstreichungs-Marker wirken -> verdoppeln
  std::wstring out;
  for (wchar_t c : w)
  {
    out += c;
    if (c == L'&')
      out += L'&';
  }
  return out;
}

void ShowMainMenu(HWND hWnd)
{
  const std::vector<std::string> favs = ReadEntryListByName(L"easytv_web_favs.json");
  const std::vector<std::string> hist = ReadEntryListByName(L"easytv_web_history.json");

  // --- Untermenue: Favoriten ---
  HMENU mFav = CreatePopupMenu();
  if (favs.empty())
    AppendMenuW(mFav, MF_STRING | MF_GRAYED, 0, L"(leer)");
  for (size_t i = 0; i < favs.size() && i < MENU_MAX_ENTRIES; ++i)
    AppendMenuW(mFav, MF_STRING, MENU_ID_FAV_BASE + (UINT)i, MenuLabel(favs[i]).c_str());

  // --- Untermenue: Verlauf ---
  HMENU mHist = CreatePopupMenu();
  if (hist.empty())
    AppendMenuW(mHist, MF_STRING | MF_GRAYED, 0, L"(leer)");
  for (size_t i = 0; i < hist.size() && i < MENU_MAX_ENTRIES; ++i)
    AppendMenuW(mHist, MF_STRING, MENU_ID_HIST_BASE + (UINT)i, MenuLabel(hist[i]).c_str());

  // --- Untermenue: Zoom ---
  HMENU mZoom = CreatePopupMenu();
  AppendMenuW(mZoom, MF_STRING, MENU_ID_ZOOM_IN,    L"Vergr\u00f6\u00dfern\tStrg  +");
  AppendMenuW(mZoom, MF_STRING, MENU_ID_ZOOM_OUT,   L"Verkleinern\tStrg  -");
  AppendMenuW(mZoom, MF_STRING, MENU_ID_ZOOM_RESET, L"Zur\u00fccksetzen (100%)\tStrg  0");

  // --- Untermenue: AdBlocker (immer aktiv, kein Aus-Schalter) ---
  std::vector<std::string> userBlocked;
  size_t totalBlocked = 0;
  {
    std::lock_guard<std::mutex> lock(g_blocklistMutex);
    userBlocked.assign(g_userBlocked.begin(), g_userBlocked.end());
    totalBlocked = g_blocklist.size();
  }

  HMENU mAdblock = CreatePopupMenu();
  AppendMenuW(mAdblock, MF_STRING, MENU_ID_AB_LOAD_SERVER,
              L"Blockliste vom Server laden");
  AppendMenuW(mAdblock, MF_STRING, MENU_ID_AB_LOAD_URL,
              L"Blockliste von URL laden \u2026");
  AppendMenuW(mAdblock, MF_STRING, MENU_ID_AB_PICK,
              L"Klick-zum-Blocken starten\tStrg+Shift+Klick");
  AppendMenuW(mAdblock, MF_SEPARATOR, 0, nullptr);

  wchar_t info[64];
  swprintf_s(info, L"Aktiv: %zu Domains", totalBlocked);
  AppendMenuW(mAdblock, MF_STRING | MF_GRAYED, 0, info);

  if (!userBlocked.empty())
  {
    AppendMenuW(mAdblock, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mAdblock, MF_STRING | MF_GRAYED, 0,
                L"Eigene Domains (klicken = entfernen):");
    for (size_t i = 0; i < userBlocked.size() && i < 50; ++i)
      AppendMenuW(mAdblock, MF_STRING, MENU_ID_AB_DOM_BASE + (UINT)i,
                  Widen(userBlocked[i]).c_str());
  }

  // --- Hauptmenue ---
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(mFav),  L"\u2605  Favoriten");
  AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(mHist), L"\u23F1  Verlauf");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(mZoom), L"\U0001F50D  Zoom");
  AppendMenuW(m, MF_STRING, MENU_ID_FULLSCREEN, L"\u26F6  Vollbild\tF11");
  if (!t_cleanMode)
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(mAdblock), L"\u26D4  AdBlocker");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, MENU_ID_DOWNLOADS, L"\u2B07  Download-Ordner \u00f6ffnen");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, MENU_ID_CLOSE, L"\u2715  Fenster schlie\u00dfen");

  // --- anzeigen (unter dem 3-Punkte-Button) ---
  RECT br{};
  if (t_tbMenu)
    GetWindowRect(t_tbMenu, &br);
  SetForegroundWindow(hWnd);
  const int sel = TrackPopupMenu(m, TPM_RIGHTALIGN | TPM_TOPALIGN | TPM_RETURNCMD,
                                 br.right, br.bottom, 0, hWnd, nullptr);
  DestroyMenu(m); // zerstoert auch alle Untermenues

  // --- Auswahl verarbeiten ---
  if (sel >= MENU_ID_FAV_BASE && sel < MENU_ID_FAV_BASE + (int)favs.size())
  {
    const std::string url = ExtractUrlField(favs[sel - MENU_ID_FAV_BASE]);
    if (t_webview && !url.empty())
      t_webview->Navigate(Widen(url).c_str());
    return;
  }
  if (sel >= MENU_ID_HIST_BASE && sel < MENU_ID_HIST_BASE + (int)hist.size())
  {
    const std::string url = ExtractUrlField(hist[sel - MENU_ID_HIST_BASE]);
    if (t_webview && !url.empty())
      t_webview->Navigate(Widen(url).c_str());
    return;
  }
  if (sel >= MENU_ID_AB_DOM_BASE && sel < MENU_ID_AB_DOM_BASE + (int)userBlocked.size())
  {
    const std::string& host = userBlocked[sel - MENU_ID_AB_DOM_BASE];
    std::wstring q = L"Domain wieder freigeben?\n\n" + Widen(host);
    if (MessageBoxW(hWnd, q.c_str(), L"EasyTV AdBlocker",
                    MB_YESNO | MB_ICONQUESTION) == IDYES)
    {
      RemoveBlockedDomain(host);
      if (t_webview)
        t_webview->Reload();
    }
    return;
  }

  switch (sel)
  {
    case MENU_ID_ZOOM_IN:    ChangeZoom(+0.1); break;
    case MENU_ID_ZOOM_OUT:   ChangeZoom(-0.1); break;
    case MENU_ID_ZOOM_RESET: ResetZoom();      break;
    case MENU_ID_FULLSCREEN: ToggleFullscreen(hWnd); break;
    case MENU_ID_AB_LOAD_SERVER:
    {
      const int count = LoadDefaultBlocklist();
      wchar_t msg[128];
      if (count >= 0)
      {
        swprintf_s(msg, L"Blockliste geladen: %d Domains.", count);
        MessageBoxW(hWnd, msg, L"EasyTV AdBlocker", MB_OK | MB_ICONINFORMATION);
        if (t_webview) t_webview->Reload();
      }
      else
        MessageBoxW(hWnd, L"Blockliste konnte nicht geladen werden.\n"
                          L"Bitte Internetverbindung pr\u00fcfen.",
                    L"EasyTV AdBlocker", MB_OK | MB_ICONERROR);
      break;
    }
    case MENU_ID_AB_LOAD_URL:
    {
      std::wstring url;
      if (!PromptForText(hWnd, L"Blocklisten-URL eingeben", L"https://", url))
        break;
      std::wstring host, path;
      bool secure = true;
      if (!ParseHttpUrlW(url, host, path, secure))
      {
        MessageBoxW(hWnd, L"Ung\u00fcltige URL (http:// oder https:// erwartet).",
                    L"EasyTV AdBlocker", MB_OK | MB_ICONWARNING);
        break;
      }
      const int count = LoadBlocklistFrom(host, path, secure);
      wchar_t msg[128];
      if (count > 0)
      {
        swprintf_s(msg, L"Blockliste geladen: %d Domains.", count);
        MessageBoxW(hWnd, msg, L"EasyTV AdBlocker", MB_OK | MB_ICONINFORMATION);
        if (t_webview) t_webview->Reload();
      }
      else if (count == 0)
        MessageBoxW(hWnd, L"Die Datei enthielt keine g\u00fcltigen Domains.\n"
                          L"Erwartet wird eine Domain pro Zeile.",
                    L"EasyTV AdBlocker", MB_OK | MB_ICONWARNING);
      else
        MessageBoxW(hWnd, L"Download fehlgeschlagen.\nURL und Verbindung pr\u00fcfen.",
                    L"EasyTV AdBlocker", MB_OK | MB_ICONERROR);
      break;
    }
    case MENU_ID_AB_PICK:
      RunScript(L"window.__easytvPickerArm && window.__easytvPickerArm();");
      ShowToast(L"Klicke jetzt auf die Werbung, die geblockt werden soll");
      break;
    case MENU_ID_DOWNLOADS:
    {
      const std::wstring dl = GetDownloadFolder();
      if (!dl.empty())
        ShellExecuteW(nullptr, L"open", dl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      break;
    }
    case MENU_ID_CLOSE:
      PostMessageW(hWnd, WM_CLOSE, 0, 0);
      break;
    default:
      break; // abgebrochen
  }
}

// ------------------------------------------------------------------
// Zentrale Tastenbehandlung. Wird von ZWEI Stellen aufgerufen:
//  1. WndProc (Fokus liegt auf dem Host-Fenster)
//  2. AcceleratorKeyPressed des WebView2-Controllers (Fokus liegt IM
//     WebView - der Normalfall!). Nur so lassen sich Chromium-eigene
//     Shortcuts wie F5=Reload abfangen bzw. ueberschreiben.
// Rueckgabe: true = Taste wurde behandelt (Standardverhalten unterdruecken)
// ------------------------------------------------------------------
bool HandleHotkey(HWND hWnd, UINT key, bool ctrl)
{
  if (key == VK_F11)
  {
    ToggleFullscreen(hWnd);
    return true;
  }
  if (ctrl && (key == VK_OEM_PLUS || key == VK_ADD))
  {
    ChangeZoom(+0.1);
    return true;
  }
  if (ctrl && (key == VK_OEM_MINUS || key == VK_SUBTRACT))
  {
    ChangeZoom(-0.1);
    return true;
  }
  if (ctrl && (key == '0' || key == VK_NUMPAD0))
  {
    ResetZoom();
    return true;
  }
  if (key == VK_ESCAPE && t_isFullscreen)
  {
    ToggleFullscreen(hWnd);
    return true;
  }
  // --- Knopfdruck-Funktionen aus dem Browser-Addon ---
  if (key == VK_F2)  // Werbung/Popups/Overlays entfernen
  {
    RunScript(JS_REMOVE_ADS);
    return true;
  }
  if (key == VK_F3)  // Cookie-Banner akzeptieren/wegklicken
  {
    RunScript(JS_ACCEPT_COOKIES);
    return true;
  }
  if (key == VK_F4)  // Klick-Hijacking blocken (_blank-Links)
  {
    RunScript(JS_BLOCK_HIJACK);
    return true;
  }
  if (key == VK_F5)  // aktuelle Seite zu EasyTV-Favoriten
  {
    AddCurrentUrlToFavorites();
    return true;
  }
  return false;
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  switch (msg)
  {
    case WM_CREATE:
      CreateToolbar(hWnd);
      return 0;

    case WM_COMMAND:
    {
      switch (LOWORD(wParam))
      {
        case IDC_TB_BACK:
          if (t_webview) t_webview->GoBack();
          break;
        case IDC_TB_FWD:
          if (t_webview) t_webview->GoForward();
          break;
        case IDC_TB_RELOAD:
          if (t_webview) t_webview->Reload();
          break;
        case IDC_TB_HOME:
          if (t_webview && !t_startUrl.empty())
            t_webview->Navigate(t_startUrl.c_str());
          break;
        case IDC_TB_FAV:
          AddCurrentUrlToFavorites();
          UpdateToolbarState();
          break;
        case IDC_TB_DOWNLOADS:
        {
          const std::wstring dl = GetDownloadFolder();
          if (!dl.empty())
            ShellExecuteW(nullptr, L"open", dl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          break;
        }
        case IDC_TB_MENU:
          ShowMainMenu(hWnd);
          break;
        default:
          break;
      }
      // Fokus zurueck ins WebView, damit Tastatur weiter dort landet
      if (LOWORD(wParam) != IDC_TB_URL && t_controller)
        t_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
      return 0;
    }

    case WM_SIZE:
      LayoutToolbar(hWnd);
      ResizeWebView(hWnd);
      return 0;

    case WM_KEYDOWN:
    {
      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (HandleHotkey(hWnd, (UINT)wParam, ctrl))
        return 0;
      break;
    }

    case WM_DESTROY:
      t_webview.Reset();
      if (t_controller)
      {
        t_controller->Close();
        t_controller.Reset();
      }
      t_environment.Reset();
      t_hWnd = nullptr;
      t_isFullscreen = false;
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void InitWebView(HWND hWnd, const std::wstring& startUrl)
{
  // Start-URL thread_local ablegen, damit die verschachtelten Callbacks
  // (die im selben Thread laufen) sie beim Navigieren nutzen koennen.
  t_startUrl = startUrl;

  const std::wstring userData = GetUserDataFolder();

  // EasyTV: Environment-Optionen setzen.
  // - MediaRouter    = aktiviert "An Gerät senden"/Cast (Chromecast, Smart-TV)
  // - PlayReady-DRM  = geschützte Medien (Disney+/Netflix nutzen auf Windows
  //                    PlayReady). WebView2 kann PlayReady, es wird hier nur
  //                    sichergestellt, dass geschützte Wiedergabe erlaubt ist.
  // Hinweis: Diese Chromium-Flags sind laut Microsoft nicht für alle Ewigkeit
  // garantiert; funktionieren aktuell aber und schalten die Cast-UI frei.
  ComPtr<ICoreWebView2EnvironmentOptions> options =
      Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
  if (options)
  {
	options->put_AdditionalBrowserArguments(
		L"--enable-features=MediaRouter,PlayReadyDrmSupport "
		L"--autoplay-policy=no-user-gesture-required "
		L"--enable-widevine-cdm");
  }

  CreateCoreWebView2EnvironmentWithOptions(
      nullptr, userData.empty() ? nullptr : userData.c_str(), options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [hWnd](HRESULT result, ICoreWebView2Environment* env) -> HRESULT
          {
            if (FAILED(result) || !env)
            {
              MessageBoxW(hWnd,
                          L"WebView2-Runtime nicht gefunden.\n"
                          L"Bitte 'Microsoft Edge WebView2 Runtime' installieren.",
                          L"EasyTV", MB_ICONERROR);
              DestroyWindow(hWnd);
              return result;
            }

            t_environment = env;  // für spätere 403-Block-Responses merken

            env->CreateCoreWebView2Controller(
                hWnd,
                Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [hWnd](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT
                    {
                      if (FAILED(result) || !controller)
                      {
                        DestroyWindow(hWnd);
                        return result;
                      }

                      t_controller = controller;
                      t_controller->get_CoreWebView2(&t_webview);

                      // --- EasyTV: Hotkeys abfangen, waehrend der Fokus IM
                      // WebView liegt (F5 waere sonst Chromium-Reload!) ---
                      {
                        EventRegistrationToken keyToken;
                        t_controller->add_AcceleratorKeyPressed(
                            Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
                                [hWnd](ICoreWebView2Controller*,
                                       ICoreWebView2AcceleratorKeyPressedEventArgs* args)
                                    -> HRESULT
                                {
                                  COREWEBVIEW2_KEY_EVENT_KIND kind{};
                                  if (FAILED(args->get_KeyEventKind(&kind)))
                                    return S_OK;
                                  if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
                                      kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)
                                    return S_OK;

                                  UINT key = 0;
                                  args->get_VirtualKey(&key);
                                  const bool ctrl =
                                      (GetKeyState(VK_CONTROL) & 0x8000) != 0;

                                  if (HandleHotkey(hWnd, key, ctrl))
                                    args->put_Handled(TRUE); // Chromium-Standard unterdruecken
                                  return S_OK;
                                })
                                .Get(),
                            &keyToken);
                      }

					 // --- Settings ---
					ComPtr<ICoreWebView2Settings> settings;
					if (t_webview && SUCCEEDED(t_webview->get_Settings(&settings)))
					{
						settings->put_IsScriptEnabled(TRUE);
						settings->put_AreDefaultContextMenusEnabled(TRUE);
						settings->put_AreDevToolsEnabled(TRUE);
						settings->put_IsStatusBarEnabled(FALSE);
						settings->put_IsZoomControlEnabled(TRUE);

						// User-Agent: normaler Chrome/Edge damit Seiten den WebView nicht blocken
						ComPtr<ICoreWebView2Settings2> settings2;
						if (SUCCEEDED(settings.As(&settings2)) && settings2)
						{
							settings2->put_UserAgent(
								L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
								L"AppleWebKit/537.36 (KHTML, like Gecko) "
								L"Chrome/126.0.0.0 Safari/537.36 Edg/126.0.0.0");
						}

						// Autofill + Passwörter speichern
						ComPtr<ICoreWebView2Settings4> settings4;
						if (SUCCEEDED(settings.As(&settings4)) && settings4)
						{
							settings4->put_IsPasswordAutosaveEnabled(TRUE);
							settings4->put_IsGeneralAutofillEnabled(TRUE);
						}


					}

                      // --- Klick-zum-Blocken: Script bei jedem Load injizieren ---
                      {
                        t_webview->AddScriptToExecuteOnDocumentCreated(
                            BLOCK_PICKER_SCRIPT, nullptr);

                        // --- EasyTV: Benutzer-Menue (easytv_menu.js) injizieren ---
                        {
                          const std::wstring userJs = LoadUserMenuScript();
                          if (!userJs.empty())
                            t_webview->AddScriptToExecuteOnDocumentCreated(
                                userJs.c_str(), nullptr);
                        }

                        // Nachrichten vom Script empfangen
                        EventRegistrationToken msgToken;
                        t_webview->add_WebMessageReceived(
                            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args)
                                    -> HRESULT
                                {
                                  LPWSTR msg = nullptr;
                                  if (SUCCEEDED(args->TryGetWebMessageAsString(&msg)) && msg)
                                  {
                                    HandleWebMessage(msg);
                                    CoTaskMemFree(msg);
                                  }
                                  return S_OK;
                                })
                                .Get(),
                            &msgToken);
                      }

                      // --- Werbe-Blockliste: in jeden Request einklinken ---
                      t_webview->AddWebResourceRequestedFilter(
                          L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                      EventRegistrationToken resToken;
                      t_webview->add_WebResourceRequested(
                          Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                              [](ICoreWebView2* sender,
                                 ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT
                              { return OnWebResourceRequested(sender, args); })
                              .Get(),
                          &resToken);

                      // --- Downloads: in "Downloads"-Ordner neben der EXE leiten ---
                      ComPtr<ICoreWebView2_4> wv4;
                      if (SUCCEEDED(t_webview.As(&wv4)) && wv4)
                      {
                        EventRegistrationToken dlToken;
                        wv4->add_DownloadStarting(
                            Callback<ICoreWebView2DownloadStartingEventHandler>(
                                [](ICoreWebView2* /*sender*/,
                                   ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT
                                {
                                  return OnDownloadStarting(args);
                                })
                                .Get(),
                            &dlToken);
                      }

                      // --- Eigene Eintraege im Rechtsklick-Menue ---
                      ComPtr<ICoreWebView2_11> wv11;
                      if (SUCCEEDED(t_webview.As(&wv11)) && wv11)
                      {
                        EventRegistrationToken ctxToken;
                        wv11->add_ContextMenuRequested(
                            Callback<ICoreWebView2ContextMenuRequestedEventHandler>(
                                [](ICoreWebView2* sender,
                                   ICoreWebView2ContextMenuRequestedEventArgs* args) -> HRESULT
                                {
                                  return OnContextMenuRequested(sender, args);
                                })
                                .Get(),
                            &ctxToken);
                      }

                      ResizeWebView(hWnd);

                      // --- EasyTV: Verlauf bei jeder Navigation mitschreiben ---
                      if (t_webview)
                      {
                        EventRegistrationToken navToken;
                        t_webview->add_NavigationCompleted(
                            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                [](ICoreWebView2*,
                                   ICoreWebView2NavigationCompletedEventArgs* args)
                                    -> HRESULT
                                {
                                  BOOL ok = FALSE;
                                  if (args)
                                    args->get_IsSuccess(&ok);
                                  if (ok)
                                    AddCurrentUrlToHistory();
                                  UpdateToolbarState();
                                  return S_OK;
                                })
                                .Get(),
                            &navToken);
                      }

                      // --- EasyTV: Toolbar bei URL-/History-Aenderung aktualisieren ---
                      if (t_webview)
                      {
                        EventRegistrationToken srcToken;
                        t_webview->add_SourceChanged(
                            Callback<ICoreWebView2SourceChangedEventHandler>(
                                [](ICoreWebView2*,
                                   ICoreWebView2SourceChangedEventArgs*) -> HRESULT
                                {
                                  UpdateToolbarState();
                                  return S_OK;
                                })
                                .Get(),
                            &srcToken);

                        EventRegistrationToken histToken;
                        t_webview->add_HistoryChanged(
                            Callback<ICoreWebView2HistoryChangedEventHandler>(
                                [](ICoreWebView2*, IUnknown*) -> HRESULT
                                {
                                  UpdateToolbarState();
                                  return S_OK;
                                })
                                .Get(),
                            &histToken);
                      }

                      // --- URL laden ---
                      if (t_webview && !t_startUrl.empty())
                        t_webview->Navigate(t_startUrl.c_str());

                      return S_OK;
                    })
                    .Get());
            return S_OK;
          })
          .Get());
}

void WindowThreadProc(std::wstring url, std::wstring title, bool enableJs, bool adblock)
{
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  // Startwerte fuer DIESES Fenster (thread_local) setzen.
  // enableJs wird ignoriert: JavaScript ist in EasyTV immer aktiv.
  (void)enableJs;
  t_adblockEnabled = adblock;
  t_cleanMode      = !adblock;

  const HINSTANCE hInst = GetModuleHandleW(nullptr);

  // Fensterklasse nur einmal global registrieren (mehrere Fenster teilen sie).
  static std::atomic<bool> classRegistered{false};
  static std::mutex classMutex;
  {
    std::lock_guard<std::mutex> lock(classMutex);
    if (!classRegistered.load())
    {
      WNDCLASSW wc{};
      wc.lpfnWndProc   = WndProc;
      wc.hInstance     = hInst;
      wc.lpszClassName = WND_CLASS;
      wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
      wc.hIcon         = LoadIconW(hInst, L"IDI_MAIN_ICON");
      wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
      RegisterClassW(&wc);
      classRegistered.store(true);
    }
  }

  // Fenster leicht versetzt platzieren, damit mehrere nicht exakt uebereinander liegen
  const int offset = (g_windowCount.load() - 1) * 40;
  int x = (GetSystemMetrics(SM_CXSCREEN) - WND_WIDTH) / 2 + offset;
  int y = (GetSystemMetrics(SM_CYSCREEN) - WND_HEIGHT) / 2 + offset;
  if (x < 0) x = 0;
  if (y < 0) y = 0;

  HWND hWnd = CreateWindowExW(0, WND_CLASS, title.c_str(), WS_OVERLAPPEDWINDOW,
                              x, y, WND_WIDTH, WND_HEIGHT,
                              nullptr, nullptr, hInst, nullptr);
  if (!hWnd)
  {
    g_windowCount.fetch_sub(1);
    CoUninitialize();
    return;
  }

  t_hWnd = hWnd;
  ShowWindow(hWnd, SW_SHOW);
  UpdateWindow(hWnd);

  InitWebView(hWnd, url);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0)
  {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  // Fenster geschlossen -> Zaehler runter
  g_windowCount.fetch_sub(1);
  CoUninitialize();
}

} // unnamed namespace

namespace EASYTV
{

static void StartWebWindow(const std::string& url, bool enableJs,
                           const std::string& title, bool adblock)
{
  // Maximal MAX_WINDOWS Fenster gleichzeitig
  int current = g_windowCount.load();
  if (current >= MAX_WINDOWS)
  {
    MessageBoxW(nullptr,
                L"Es sind bereits die maximale Anzahl an Fenstern geöffnet (3).\n"
                L"Bitte schließe zuerst ein Fenster.",
                L"EasyTV", MB_ICONINFORMATION | MB_OK | MB_TOPMOST);
    return;
  }

  // Zaehler hoch, Fenster starten
  g_windowCount.fetch_add(1);

  // Blockliste wird NICHT mehr automatisch geladen - nur noch auf
  // Knopfdruck ueber das AdBlocker-Menue. Die eigenen (per Klick
  // geblockten) Domains werden aber aus der Datei wiederhergestellt.
  EnsureUserBlockedLoaded();

  // Jedes Fenster laeuft in eigenem Thread; URL/Titel/JS als Parameter mitgeben.
  std::thread(WindowThreadProc, Widen(url), Widen(title), enableJs, adblock).detach();
}

// Normaler EasyTV-Browser: Adblocker IMMER aktiv, ohne Ausnahmen.
void OpenWeb(const std::string& url, bool enableJs, const std::string& title)
{
  StartWebWindow(url, enableJs, title, true);
}

// Clean-Browser OHNE Adblocker: nur fuer Script-Aufrufe gedacht
// (z.B. Login-Seiten, die mit Adblock Probleme machen).
void OpenWebClean(const std::string& url, const std::string& title)
{
  StartWebWindow(url, true, title, false);
}

void CloseWeb()
{
  // Schliesst KEIN bestimmtes Fenster mehr (es gibt ja mehrere).
  // Diese Funktion bleibt fuer Kompatibilitaet, macht aber nichts Gezieltes.
  // Zum Schliessen nutzt der Nutzer das Fenster-X oder ESC.
}

} // namespace EASYTV

#endif // TARGET_WINDOWS
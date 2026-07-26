/*
 *  EasyTV Updater (Windows) - Implementierung
 *
 *  Versionsquelle: VERSION_TAG aus der version.txt (Kodi-Root),
 *  eingebacken in die EXE via CCompileInfo::GetSuffix().
 *  Beispiel: VERSION_TAG 1.0  ->  GetSuffix() == "1.0"
 *  WICHTIG: Der Tag MUSS eine reine Zahl im Format major.minor sein
 *           (1.0, 1.1, 2.0 ...), damit der Vergleich funktioniert.
 */

#ifdef TARGET_WINDOWS

#include "EasyTvUpdater.h"

#include "CompileInfo.h"

#include <windows.h>
#include <winhttp.h>
#include <commctrl.h>
#include <shellapi.h>

#include <string>
#include <vector>
#include <sstream>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{

// ------------------------------------------------------------------
// KONFIGURATION – hier deine Server-URLs
// ------------------------------------------------------------------
constexpr wchar_t UPDATE_HOST[]     = L"easy-tv.org";
constexpr wchar_t VERSION_PATH[]    = L"/apis/easytvwin/ver/version.txt";
constexpr wchar_t EXE_PATH[]        = L"/apis/easytvwin/dl/easytv.exe";
constexpr INTERNET_PORT UPDATE_PORT = INTERNET_DEFAULT_HTTPS_PORT;

constexpr wchar_t APP_TITLE[]       = L"EasyTV Update";

// ------------------------------------------------------------------
// Version: {major, minor}  (z.B. 21.3 -> {21,3}, 2.10 -> {2,10})
// ------------------------------------------------------------------
struct Version
{
  int major{0};
  int minor{0};

  // echter numerischer Vergleich: 2.10 > 2.9
  bool operator>(const Version& o) const
  {
    if (major != o.major)
      return major > o.major;
    return minor > o.minor;
  }
};

Version ParseVersion(const std::string& s)
{
  Version v;
  // erlaubt "21.3", "21.3-Omega", "  21.3 \n" etc. – nimmt nur die ersten zwei Zahlen
  std::string cleaned;
  for (char c : s)
  {
    if ((c >= '0' && c <= '9') || c == '.')
      cleaned += c;
    else if (c == '-' || c == ' ' || c == '\r' || c == '\n' || c == '\t')
      break; // ab Tag/Whitespace abbrechen
  }
  std::istringstream iss(cleaned);
  std::string part;
  if (std::getline(iss, part, '.'))
    v.major = std::atoi(part.c_str());
  if (std::getline(iss, part, '.'))
    v.minor = std::atoi(part.c_str());
  return v;
}

Version GetLocalVersion()
{
  // EasyTV-Version kommt aus VERSION_TAG (version.txt) -> CCompileInfo::GetSuffix()
  // z.B. VERSION_TAG 1.0  ->  GetSuffix() liefert "1.0"
  const char* suffix = CCompileInfo::GetSuffix();
  if (suffix && *suffix)
    return ParseVersion(std::string(suffix));

  // Kein Tag gesetzt -> als 0.0 behandeln (Server-Version ist dann immer höher)
  return Version{0, 0};
}

void ShowError(const std::wstring& msg)
{
  MessageBoxW(nullptr, msg.c_str(), APP_TITLE, MB_ICONERROR | MB_OK | MB_TOPMOST);
}

// ------------------------------------------------------------------
// HTTPS GET der version.txt -> Inhalt als std::string
// Rückgabe: true bei Erfolg
// ------------------------------------------------------------------
bool HttpGetString(const wchar_t* path, std::string& out)
{
  bool ok = false;
  HINTERNET hSession = WinHttpOpen(L"EasyTV-Updater/1.0",
                                   WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession)
    return false;

  HINTERNET hConnect = WinHttpConnect(hSession, UPDATE_HOST, UPDATE_PORT, 0);
  if (hConnect)
  {
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (hRequest)
    {
      if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(hRequest, nullptr))
      {
        // HTTP-Statuscode prüfen (muss 200 sein)
        DWORD statusCode = 0;
        DWORD size = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &size,
                            WINHTTP_NO_HEADER_INDEX);
        if (statusCode == 200)
        {
          DWORD avail = 0;
          do
          {
            avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail))
              break;
            if (avail == 0)
              break;
            std::vector<char> buf(avail);
            DWORD read = 0;
            if (WinHttpReadData(hRequest, buf.data(), avail, &read))
              out.append(buf.data(), read);
          } while (avail > 0);
          ok = true;
        }
      }
      WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
  }
  WinHttpCloseHandle(hSession);
  return ok;
}

// ------------------------------------------------------------------
// Fortschrittsfenster (einfach, eigene Klasse + Progressbar)
// ------------------------------------------------------------------
struct ProgressWindow
{
  HWND hWnd{nullptr};
  HWND hBar{nullptr};
  HWND hText{nullptr};

  void Create()
  {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    static const wchar_t* cls = L"EasyTvUpdateProgress";

    WNDCLASSW wc{};
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = hInst;
    wc.lpszClassName = cls;
    wc.hCursor       = LoadCursorW(nullptr, IDC_APPSTARTING);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    const int w = 420, h = 130;
    const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    hWnd = CreateWindowExW(WS_EX_TOPMOST, cls, APP_TITLE,
                           WS_POPUP | WS_CAPTION | WS_VISIBLE,
                           x, y, w, h, nullptr, nullptr, hInst, nullptr);

    hText = CreateWindowExW(0, L"STATIC", L"EasyTV wird aktualisiert – bitte warten…",
                            WS_CHILD | WS_VISIBLE,
                            20, 15, w - 60, 20, hWnd, nullptr, hInst, nullptr);

    hBar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                           WS_CHILD | WS_VISIBLE,
                           20, 50, w - 60, 24, hWnd, nullptr, hInst, nullptr);
    SendMessageW(hBar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

    UpdateWindow(hWnd);
    Pump();
  }

  void SetPercent(int p)
  {
    if (hBar)
      SendMessageW(hBar, PBM_SETPOS, p, 0);
    Pump();
  }

  void SetText(const std::wstring& t)
  {
    if (hText)
      SetWindowTextW(hText, t.c_str());
    Pump();
  }

  void Pump()
  {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  void Destroy()
  {
    if (hWnd)
    {
      DestroyWindow(hWnd);
      hWnd = nullptr;
    }
  }
};

// ------------------------------------------------------------------
// EXE herunterladen mit Fortschritt -> Zielpfad
// ------------------------------------------------------------------
bool DownloadExe(const std::wstring& targetPath, ProgressWindow& pw)
{
  bool ok = false;

  HINTERNET hSession = WinHttpOpen(L"EasyTV-Updater/1.0",
                                   WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession)
    return false;

  HINTERNET hConnect = WinHttpConnect(hSession, UPDATE_HOST, UPDATE_PORT, 0);
  if (hConnect)
  {
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", EXE_PATH, nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (hRequest)
    {
      if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(hRequest, nullptr))
      {
        DWORD statusCode = 0;
        DWORD scSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSize,
                            WINHTTP_NO_HEADER_INDEX);

        if (statusCode == 200)
        {
          // Gesamtgröße für den Fortschritt (Content-Length)
          DWORD contentLength = 0;
          DWORD clSize = sizeof(contentLength);
          WinHttpQueryHeaders(hRequest,
                              WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &contentLength, &clSize,
                              WINHTTP_NO_HEADER_INDEX);

          HANDLE hFile = CreateFileW(targetPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
          if (hFile != INVALID_HANDLE_VALUE)
          {
            DWORD totalRead = 0;
            DWORD avail = 0;
            bool readOk = true;
            do
            {
              avail = 0;
              if (!WinHttpQueryDataAvailable(hRequest, &avail))
              {
                readOk = false;
                break;
              }
              if (avail == 0)
                break;

              std::vector<char> buf(avail);
              DWORD read = 0;
              if (!WinHttpReadData(hRequest, buf.data(), avail, &read))
              {
                readOk = false;
                break;
              }
              DWORD written = 0;
              WriteFile(hFile, buf.data(), read, &written, nullptr);
              totalRead += read;

              if (contentLength > 0)
              {
                int pct = static_cast<int>((static_cast<long long>(totalRead) * 100) / contentLength);
                if (pct > 100) pct = 100;
                pw.SetPercent(pct);
              }
              else
              {
                pw.Pump(); // ohne Content-Length: Fenster wenigstens responsive halten
              }
            } while (avail > 0);

            CloseHandle(hFile);

            // Erfolg nur, wenn wir sauber durchgelesen haben und (falls bekannt) die Größe passt
            if (readOk && (contentLength == 0 || totalRead >= contentLength))
            {
              pw.SetPercent(100);
              ok = true;
            }
          }
        }
      }
      WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
  }
  WinHttpCloseHandle(hSession);
  return ok;
}

std::wstring GetTempExePath()
{
  wchar_t tempDir[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tempDir);
  return std::wstring(tempDir) + L"easytv_update.exe";
}

} // unnamed namespace

namespace EASYTV
{

bool RunUpdateCheck()
{
  // 1. version.txt vom Server holen
  std::string serverVerRaw;
  if (!HttpGetString(VERSION_PATH, serverVerRaw))
  {
    // Server nicht erreichbar -> per Vorgabe: App startet NICHT
    ShowError(L"EasyTV konnte den Update-Server nicht erreichen.\n\n"
              L"Bitte prüfe deine Internetverbindung und versuche es erneut.");
    return false;
  }

  const Version serverVer = ParseVersion(serverVerRaw);
  const Version localVer  = GetLocalVersion();

  // Ungültige/leere version.txt abfangen (nicht versehentlich alle aussperren,
  // aber auch nicht ungeprüft weiterlaufen)
  if (serverVer.major == 0 && serverVer.minor == 0)
  {
    ShowError(L"EasyTV hat eine ungültige Versionsinformation vom Server erhalten.\n\n"
              L"Bitte versuche es später erneut.");
    return false;
  }

  // 2. Vergleich
  if (!(serverVer > localVer))
  {
    // lokale Version ist aktuell (oder neuer) -> normal starten
    return true;
  }

  // 3. Update nötig -> Fortschrittsfenster + Download
  ProgressWindow pw;
  pw.Create();
  pw.SetText(L"Neue EasyTV-Version wird heruntergeladen…");

  const std::wstring exePath = GetTempExePath();
  const bool dl = DownloadExe(exePath, pw);

  if (!dl)
  {
    pw.Destroy();
    ShowError(L"Der Download der neuen EasyTV-Version ist fehlgeschlagen.\n\n"
              L"Bitte versuche es später erneut.");
    return false;
  }

  pw.SetText(L"Installation wird gestartet…");

  // 4. Installer starten
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask  = SEE_MASK_NOASYNC;
  sei.lpVerb = L"open";
  sei.lpFile = exePath.c_str();
  sei.nShow  = SW_SHOWNORMAL;

  const BOOL started = ShellExecuteExW(&sei);

  pw.Destroy();

  if (!started)
  {
    ShowError(L"Die neue Version wurde geladen, konnte aber nicht gestartet werden.\n\n"
              L"Bitte installiere das Update manuell.");
    return false;
  }

  // Update läuft -> diese (alte) Instanz beendet sich
  return false;
}

} // namespace EASYTV

#endif // TARGET_WINDOWS

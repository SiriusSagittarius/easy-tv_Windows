/*
 *  EasyTV - zentrale Einbindung des WebView2 SDK
 *
 *  Warum diese Datei:
 *  Die EasyTV-Quellen werden nicht im Target aus xbmc/platform/win32/CMakeLists.txt
 *  kompiliert, sondern im uebergeordneten Target (libeasytv). include_directories()
 *  und link_directories() sind in CMake aber VERZEICHNIS-scoped und erreichen dieses
 *  Target nicht. Ein blankes #include <WebView2.h> schlaegt deshalb fehl.
 *
 *  Loesung: __has_include prueft, ob der Include-Pfad gesetzt ist.
 *    - gesetzt  -> sauberes <WebView2.h> (bevorzugt)
 *    - nicht    -> Fallback auf den absoluten SDK-Pfad
 *
 *  Damit gibt es genau EINE Stelle, an der der SDK-Pfad steht. Wer das SDK
 *  woanders liegen hat, aendert nur EASYTV_WEBVIEW2_SDK_DIR hier - oder setzt
 *  den Include-/Lib-Pfad projektweit, dann greift automatisch der obere Zweig.
 */

#pragma once

// Fallback-Pfad zum entpackten WebView2 SDK (nur relevant, wenn der
// Include-Pfad NICHT projektweit gesetzt ist).
#ifndef EASYTV_WEBVIEW2_SDK_DIR
#define EASYTV_WEBVIEW2_SDK_DIR "C:/npm/webview2sdk"
#endif

#if __has_include(<WebView2.h>)

  // Include-Pfad ist gesetzt - sauberer Weg.
  #include <WebView2.h>
  #include <WebView2EnvironmentOptions.h>
  #pragma comment(lib, "WebView2LoaderStatic.lib")

#elif __has_include("C:/npm/webview2sdk/include/WebView2.h")

  // Fallback: absoluter Pfad.
  #include "C:/npm/webview2sdk/include/WebView2.h"
  #include "C:/npm/webview2sdk/include/WebView2EnvironmentOptions.h"
  #pragma comment(lib, "C:/npm/webview2sdk/x64/WebView2LoaderStatic.lib")

#else

  #error "EasyTV: WebView2 SDK nicht gefunden. Bitte EASYTV_WEBVIEW2_SDK_DIR in EasyTvWebView2Sdk.h anpassen oder den Include-Pfad projektweit setzen."

#endif

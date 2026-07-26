# ==========================================================================
#  EasyTV: WebView2 SDK
# --------------------------------------------------------------------------
#  WICHTIG: include_directories()/link_directories() waeren hier WIRKUNGSLOS.
#  Die Quellen aus diesem Verzeichnis werden nicht in einem hier definierten
#  Target kompiliert, sondern im uebergeordneten Target (libeasytv). Beide
#  Befehle sind in CMake verzeichnis-scoped und erreichen dieses Target nicht
#  -> "Cannot open include file: WebView2.h".
#
#  Die Pfad-Aufloesung passiert deshalb in EasyTvWebView2Sdk.h per
#  __has_include. Hier wird nur noch geprueft, ob das SDK ueberhaupt da ist,
#  damit der Fehler frueh und verstaendlich kommt.
#
#  Erwartete Struktur:
#    <WEBVIEW2_SDK_DIR>\include\WebView2.h
#    <WEBVIEW2_SDK_DIR>\x64\WebView2LoaderStatic.lib
# ==========================================================================
set(WEBVIEW2_SDK_DIR "C:/npm/webview2sdk" CACHE PATH "Pfad zum entpackten WebView2 SDK")

if(NOT EXISTS "${WEBVIEW2_SDK_DIR}/include/WebView2.h")
  message(FATAL_ERROR
    "\n=====================================================================\n"
    "EasyTV: WebView2.h NICHT gefunden unter:\n"
    "  ${WEBVIEW2_SDK_DIR}/include/WebView2.h\n\n"
    "Bitte WEBVIEW2_SDK_DIR setzen und den Pfad zusaetzlich in\n"
    "EasyTvWebView2Sdk.h eintragen.\n"
    "=====================================================================\n")
endif()

if(NOT EXISTS "${WEBVIEW2_SDK_DIR}/x64/WebView2LoaderStatic.lib")
  message(FATAL_ERROR
    "\n=====================================================================\n"
    "EasyTV: WebView2LoaderStatic.lib NICHT gefunden unter:\n"
    "  ${WEBVIEW2_SDK_DIR}/x64/WebView2LoaderStatic.lib\n"
    "=====================================================================\n")
endif()

message(STATUS "EasyTV: WebView2 SDK gefunden in ${WEBVIEW2_SDK_DIR}")

set(SOURCES CharsetConverter.cpp
            EasyTvAuth.cpp
            CPUInfoWin32.cpp
            EasyTvUpdater.cpp
            EasyTvWebView.cpp
            Environment.cpp
            GPUInfoWin32.cpp
            MemUtils.cpp
            MessagePrinter.cpp
            dxerr.cpp
            Filesystem.cpp
            pch.cpp
            PlatformWin32.cpp
            WIN32Util.cpp
            WindowHelper.cpp
            XTimeUtils.cpp)

set(HEADERS CharsetConverter.h
            EasyTvAuth.h
            CPUInfoWin32.h
            EasyTvUpdater.h
            EasyTvWebView.h
            EasyTvWebView2Sdk.h
            dirent.h
            dxerr.h
            GPUInfoWin32.h
            IMMNotificationClient.h
            my_ntddcdrm.h
            my_ntddscsi.h
            netdb.h
            pch.h
            PlatformDefs.h
            PlatformWin32.h
            resource.h
            unistd.h
            WIN32Util.h
            WindowHelper.h)

core_add_library(platform_win32)

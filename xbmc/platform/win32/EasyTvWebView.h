/*
 *  EasyTV WebView (WebView2) - universelles Browser-Fenster
 *
 *  EIN Fenster für alles: Forum, Login/Registrierung, Browser-Addon.
 *  Die zu ladende URL wird als Parameter übergeben.
 *
 *  Features:
 *    - beliebige URL als Parameter
 *    - Cookies/Login bleiben erhalten (eigener Profilordner)
 *    - JavaScript immer aktiv
 *    - Werbe-Blockliste (Domains, vom Server geladen) - keine Whitelist-Ausnahmen
 *    - Klick-zum-Blocken (Element im WebView markieren -> Domain auf Blockliste)
 *    - Vollbild-Toggle (F11) + Zoom (Strg +/-/0)
 *    - Favoritenintegration (F5) + automatischer Verlauf
 *    - Erweiterbar per easytv_menu.js (kein Rekompilieren noetig)
 *    - Clean-Modus (OpenWebClean): kein Adblocker, fuer Logins
 *
 *  Benötigt: WebView2 SDK (NuGet: Microsoft.Web.WebView2)
 *  Läuft in eigenem Thread mit eigener Message-Loop.
 */

#pragma once

#ifdef TARGET_WINDOWS

#include <string>

namespace EASYTV
{

/*!
 * \brief Normaler EasyTV-Browser: Adblocker IMMER aktiv, ohne Ausnahmen.
 *        Non-blocking (kehrt sofort zurueck).
 *
 * \param url          Die zu ladende URL (z.B. "https://easy-tv.org")
 * \param enableJs     Wird ignoriert - JavaScript ist in EasyTV immer aktiv.
 * \param title        Fenstertitel (Standard "EasyTV")
 */
void OpenWeb(const std::string& url,
             bool enableJs = true,
             const std::string& title = "EasyTV");

/*!
 * \brief Clean-Browser OHNE Adblocker.
 *        Nur fuer Script-Aufrufe gedacht, z.B. Login-Seiten.
 *        Adblock-Schalter im Kontextmenue ist in diesem Modus ausgeblendet.
 *        Non-blocking (kehrt sofort zurueck).
 *
 * \param url          Die zu ladende URL
 * \param title        Fenstertitel (Standard "EasyTV Login")
 */
void OpenWebClean(const std::string& url,
                  const std::string& title = "EasyTV Login");

/*!
 * \brief Schliesst alle offenen WebView-Fenster.
 */
void CloseWeb();

} // namespace EASYTV

#endif // TARGET_WINDOWS

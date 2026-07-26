/*
 *  EasyTV Auth - Login, API-Checks, Pro-Handling
 *  Wird in WinMain.cpp direkt nach RunUpdateCheck() aufgerufen.
 */

#pragma once

#ifdef TARGET_WINDOWS

namespace EasyTvAuth
{

/*!
 * \brief Hauptfunktion - beim EasyTV-Start aufrufen, NACH RunUpdateCheck().
 *        Prüft Erststart vs. Folgestart, zeigt Login-Dialog,
 *        lädt advancedsettings.xml bei Pro-Usern.
 * \return true  = EasyTV darf starten.
 *         false = Abbruch (kein Internet, Login abgebrochen, nicht registriert).
 */
bool RunStartup();

/*!
 * \brief Zeigt den Login-Dialog gezielt zum Ändern der Zugangsdaten,
 *        unabhängig vom aktuellen Anmeldestatus. Wird über den
 *        Kommandozeilen-Schalter "--change-login" in WinMain.cpp aufgerufen.
 * \return true  = Zugangsdaten wurden erfolgreich geändert.
 *         false = Dialog abgebrochen oder Nutzer hat aufgegeben.
 */
bool ShowChangeCredentialsDialog();

} // namespace EasyTvAuth

#endif // TARGET_WINDOWS

/*
 *  EasyTV Updater (Windows)
 *  Zwangsupdate-Check, ausgeführt ganz früh in WinMain – BEVOR Kodi startet.
 *
 *  Ablauf:
 *    1. version.txt vom Server laden (HTTPS)
 *    2. Server-Version mit eingebauter Version (CCompileInfo) vergleichen
 *    3. Server-Version höher  -> easytv.exe laden (Fortschrittsfenster) -> Installer starten -> false zurück (App beenden)
 *       Server-Version gleich -> true zurück (App startet normal)
 *       Server NICHT erreichbar -> App-Meldung + false (App startet NICHT)
 *
 *  Bewusst KEINE Kodi-Header nötig außer CompileInfo -> läuft vor der Kodi-Initialisierung.
 */

#pragma once

#ifdef TARGET_WINDOWS

namespace EASYTV
{

/*!
 * \brief Führt den Zwangsupdate-Check aus.
 * \return true  = Version aktuell, EasyTV darf normal weiterstarten.
 *         false = App muss sich beenden (Update läuft ODER Server nicht erreichbar).
 */
bool RunUpdateCheck();

} // namespace EASYTV

#endif // TARGET_WINDOWS

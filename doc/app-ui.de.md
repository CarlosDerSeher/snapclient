# App UI – Anleitung

[English](app-ui.md) (dort auch die technischen Einzelheiten)

![Snapclient mit der App UI auf drei Handys](img/app-ui-hero.jpg)

Eine Weboberfläche auf einer Seite, für Handy und PC, auf Deutsch und Englisch, hell und dunkel. Sie ist
beim Amped-ESP32-S3-Plus eingeschaltet, bei allen anderen Boards aus (`CONFIG_SNAPCLIENT_APP_UI`).
Die Bilder zeigen die echte Oberfläche mit Beispieldaten.

## Schnellstart

1. Firmware aufspielen und das Board mit dem WLAN verbinden.
2. Im Browser `http://snapclient.local/` oder die IP-Adresse des Boards öffnen.
3. **Netzwerk:** Namen vergeben und den Snapserver eintragen, falls er nicht von selbst gefunden wird.
4. **System:** Passwort einrichten.
5. **Start:** eine Stunde Musik spielen und nach Aussetzern sehen.

## Start: Signal, Aussetzer und Puffer

![Startseite auf PC und Handy](img/app-ui-dropouts.jpg)

Der Verlauf zeigt das WLAN-Signal der letzten Stunde, ein Punkt markiert einen Aussetzer. Er beginnt nach
jedem Neustart leer. Pausen zählen in der Regel nicht als Aussetzer.

Der Puffer ist der Musikvorrat im Board. Stockt das WLAN, spielt es daraus weiter.

|             | gut        | mittel          | schwach / knapp |
|-------------|------------|-----------------|-----------------|
| WLAN-Signal | ab −67 dBm | −68 bis −75 dBm | unter −75 dBm   |
| Puffer      | ab 70 %    | 30 bis 70 %     | unter 30 %      |

Die Prozente beziehen sich auf den Puffer, der am Server eingestellt ist (`buffer` in `snapserver.conf`).

## Klang

![Klang mit Frequenzgang](img/app-ui-sound.jpg)

Neutral, Bass und Höhen, Bassanhebung oder Bi-Amp. Änderungen sind sofort hörbar. Die Kurve ist
vereinfacht, keine Messung.

## Passwort, Update und Überwachung

![System und Netzwerk mit Passwort, Update und SNMP](img/app-ui-monitor.jpg)

- **Passwort** (System): 8 bis 64 Zeichen, schützt Einstellungen und Updates. Die Verbindung ist nicht
  verschlüsselt, deshalb ein eigenes Passwort nehmen. Vergessen? Dann den Speicher per USB löschen und das
  vollständige Image neu flashen; alle Einstellungen gehen dabei verloren.
- **Firmware-Update** (System): die Datei mit der Endung `-ota.bin` wählen. Vor einer Datei für ein anderes
  Board wird gewarnt. Startet die neue Firmware nicht richtig, kehrt das Board zur alten zurück.
- **SNMP** (Netzwerk): aus, bis eine Community festgelegt ist. Version 2c, nur lesen. Werte und OIDs stehen
  in der [englischen Fassung](app-ui.md#snmp) und in der [MIB-Datei](SNAPCLIENT-MIB.txt).
- **Strom sparen** (Netzwerk): ab Werk aus, das ist stabiler.

## Automatischer Neustart

| Auslöser | Einstellbar |
|---|---|
| Das System ist 30 Sekunden lang blockiert | nein, immer an (Amped-ESP32-S3-Plus) |
| 15 Minuten lang kein Netzwerk; bleibt es weg, werden die Abstände länger, höchstens 4 Stunden | nein, immer an |
| Regelmäßig, wenn seit 30 Minuten nichts spielt | System: Aus, Wöchentlich, Monatlich; ab Werk aus |

Unter „System“ steht, warum das Board zuletzt gestartet ist.

# tty_beats

Loop-Produktion im Terminal. Die Engine (`tbd`) spielt ab und zeigt im eigenen
Fenster Spuren, Patterns und Playhead; unten tippt man Befehle direkt ein.
Dieselben Befehle gehen von außen per `tb <befehl>`, so steuert z.B. eine KI mit.
Kurze Befehle, echte Einheiten, klare Antworten.

## Build & Start

```sh
make            # build/tbd, build/tb
make samples    # synthetisches Drum-Kit nach samples/
build/tbd projects/demo.tb      # Engine + TUI starten (JACK/PipeWire), Demo laden
```

Im tbd-Fenster: `play`, `help`, `quit`. Pfeil hoch/runter = History, Mausrad oder PgUp/PgDn scrollt das Log.

Ohne erreichbaren JACK/PipeWire-Server läuft `tbd` offline auf interner Uhr
(stumm, aber Status, Meter und `render` funktionieren). `--offline` erzwingt das.

## Beispiele

```sh
tb status                         # alles auf einen Blick, inkl. Peak-Meter
tb tempo 125
tb track 3 gain +=3               # Spur 3 lauter
tb fx bass add comp threshold=-20 ratio=4 attack=5ms
tb track kick pattern "X...x...X...x..."
tb t kick b 4 "X...x...X.x.xxxx"  # nur Takt 4 ersetzen (Fill); Kürzel t/p/b = track/pattern/bar
tb t add free perc rim.wav "x.x.."  # Free-Spur: läuft auf eigener Länge, ignoriert den Loop
tb "lfo add wobble sine 1/8 ; lfo wobble to bass.filter.cutoff 1500"   # LFO, Amount in Hz
tb lfo add drift tri 0.3hz ; tb lfo drift to wobble.rate 0.5            # frei laufend, moduliert LFO
tb track hat nudge 0 25           # Microtiming pro Step in % eines 16tels -> Shuffle
tb "track hat choke 1 ; track openhat choke 1"     # Closed Hat schneidet Open Hat ab
tb "track hat mute ; fx master add delay time=240"   # atomar: eine Änderung
tb render out.wav 4               # Offline-Render, gibt Peak/RMS aus
tb undo
tb help                           # komplette Referenz (kommt von tbd)
tb help choke                     # nur die passenden Einträge
```

## Aufbau

```
src/model.h      Projektmodell (nur Werte)
src/engine.*     Echtzeit-Engine, Snapshots, Plugin-Instanzen, Sample-Laden
src/daemon.cpp   tbd: Befehle, Hilfe, Undo, Save/Load, Render, Socket, JACK/Offline
src/tui.*        Terminal-UI im tbd-Fenster (ANSI, kein ncurses)
src/util.h       gemeinsame Formatierung
src/tb.cpp       tb: dünner Client
include/tb_plugin.h   Plugin-Interface (C-ABI)
plugins/*.cpp    Insert-Effekte, werden von tbd selbst kompiliert
tools/gensamples.cpp  erzeugt samples/*.wav
projects/*.tb    Projekte = Skripte aus tb-Befehlen
```

- **Atomare Änderungen:** Jede Anfrage (auch mehrere Befehle mit `;`) wird aufs
  Modell angewendet, daraus entsteht ein neuer unveränderlicher Snapshot, der per
  Pointer-Swap in den Audio-Thread geht. Schlägt ein Befehl fehl, wird nichts übernommen.
- **Plugins:** `plugins/<name>.cpp` anlegen, `tb plugin build <name>`. Laufende
  Instanzen werden auf den neuen Code umgestellt, Parameter bleiben erhalten.
  Compiler-Fehler kommen als Antwort zurück.
- **Socket:** `.tb.sock` im Projektordner, überschreibbar mit `TB_SOCKET`.

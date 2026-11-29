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
tb bass p x.x.x.x.                # Namen gehen auch ohne "track": Spur, LFO, eindeutiger Effekt
tb t bass fx add comp threshold=-20 ratio=4 attack=5ms
tb t bass fx comp                 # Parameter mit Wert, Bereich, Default
tb t bass comp ratio 6 attack 2   # Parameter ändern ("fx" darf fehlen)
tb t clap delay time 1/8d         # Notenwert: folgt dem Tempo (wie LFO-Rates)
tb track kick pattern "X...x...X...x..."
tb t kick b 4 "X...x...X.x.xxxx"  # nur Takt 4 ersetzen (Fill); Kürzel t/p/b = track/pattern/bar
tb t hat p "x.x.x.x[4]x.x.x.x[8]{25%}"  # Repeat 4x im Step (64tel); [8]{25%}: Repeat mit 25% Chance
tb t kick step 2.3.1 X            # einzelner Step (Takt.Beat.16tel oder Nummer), Kürzel s
tb kick s 20 gain -4               # Parameter-Lock nur für diesen Step (auch Effekt-Params, {20%})
tb t add lead synth poly "x:c3...x:eb3(2)...x:g3,bb3(50%)"   # Synth-Spur: Noten, Akkorde, Längen
tb lead poly cutoff 800            # Instrument-Parameter wie Effekt-Parameter
tb t add ext midi 1 "x:c2...x:g2..."   # MIDI out (JACK, z.B. Scarlett), Kanal 1
tb pl note c4 ; tb pl p "x:c4.x:g4."   # Noten auf Sample-Spuren = Tonhöhe relativ zum Grundton
tb t add free perc rim.wav "x.x.."  # Free-Spur: läuft auf eigener Länge, ignoriert den Loop
tb "lfo add wobble sine 1/8 ; lfo wobble to bass filter cutoff 1500"   # LFO, Amount in Hz
tb lfo add drift tri 0.3hz ; tb lfo drift to wobble rate 0.5            # frei laufend, moduliert LFO
tb t kick sidechain bass -10 1/8  # Sidechain - ein Makro aus macros.tb
tb track hat nudge 0 25           # Microtiming pro Step in % eines 16tels -> Shuffle
tb "track hat choke 1 ; track openhat choke 1"     # Closed Hat schneidet Open Hat ab
tb "track hat mute ; master fx add delay time=240"   # atomar: eine Änderung
tb samples play pad_warm.wav ; tb samples stop   # Sample vorhören / abbrechen
tb render out.wav 4               # Offline-Render, gibt Peak/RMS aus
tb undo
tb help                           # komplette Referenz (kommt von tbd)
tb help choke                     # nur die passenden Einträge
                                  # unvollständige Befehle zeigen, was als nächstes kommen kann
tb lfo wobble to                  # -> Spuren/LFOs, dann "... to bass" -> gain pan pitch Effekte, ...
```

## Tests

```sh
make test                  # alles: Unit-Tests der Engine + Tests des Daemons (ca. 1 Minute)
tests/run.sh -k lfo        # nur Tests, deren Name "lfo" enthält
```

Gebaut und getestet wird in einer Kopie unter `$TMPDIR/tty_beats_stage`, ein laufendes `tbd` stört nicht.

## Aufbau

```
src/model.h      Projektmodell (nur Werte)
src/engine.*     Echtzeit-Engine, Snapshots, Plugin-Instanzen, Sample-Laden
src/daemon.cpp   tbd: Befehle, Hilfe, Undo, Save/Load, Render, Socket, JACK/Offline
src/tui.*        Terminal-UI im tbd-Fenster (ANSI, kein ncurses)
src/util.h       gemeinsame Formatierung
src/tb.cpp       tb: dünner Client
macros.tb        Makros: Befehlsmuster -> Befehle, wird bei Änderung neu geladen
include/tb_plugin.h   Plugin-Interface (C-ABI)
plugins/<name>/<name>.cpp   Insert-Effekte, werden von tbd selbst kompiliert
plugins/<name>/presets/*.pre   Presets des Plugins (`param=wert`, eins pro Zeile)
tools/gensamples.cpp  erzeugt samples/*.wav
projects/*.tb    Projekte = Skripte aus tb-Befehlen
```

- **Atomare Änderungen:** Jede Anfrage (auch mehrere Befehle mit `;`) wird aufs
  Modell angewendet, daraus entsteht ein neuer unveränderlicher Snapshot, der per
  Pointer-Swap in den Audio-Thread geht. Schlägt ein Befehl fehl, wird nichts übernommen.
- **Instrumente:** Plugins mit `note_on`/`note_off` (siehe `plugins/poly/poly.cpp`) sind Instrumente
  und stehen auf Synth-Spuren als erster Effekt.
- **Plugins:** `plugins/<name>/<name>.cpp` anlegen, `tb plugin build <name>`. Laufende
  Instanzen werden auf den neuen Code umgestellt, Parameter bleiben erhalten.
  Compiler-Fehler kommen als Antwort zurück.
- **Presets:** `tb track bass fx filter preset save dub` / `preset load dub` (ohne Namen: Liste);
  im Effekt-Menü der TUI unter "presets…".
- **Socket:** `.tb.sock` im Projektordner, überschreibbar mit `TB_SOCKET`.

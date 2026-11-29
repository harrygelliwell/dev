# tty_beats

Loop-Produktion im Terminal: `tbd` (Engine + TUI) läuft im Terminal des Users, gesteuert wird
über `build/tb <befehl>`. Mensch und KI benutzen dieselben Befehle.

## Live-Steuerung

- `tbd` läuft als User `drdr` in dessen Terminal (JACK/PipeWire). Claude startet ihn nicht selbst.
- Erst den Zustand holen: `build/tb status` (oder `status json`). Befehle: `build/tb help`,
  gezielt `build/tb help <wort>`. Ein unvollständiger Befehl zeigt seine Hilfe selbst,
  z.B. `build/tb lfo wobble to bass filter` listet die möglichen Ziele mit Wertebereich.
- Zusammengehörige Änderungen in einem Aufruf: `build/tb "a ; b ; c"`. Das wird atomar
  übernommen und ist als ein Schritt rückgängig zu machen (`undo`).
- Claude hört nichts. Prüfen über die Peak-Meter in `status` (CLIP beachten) oder
  `build/tb render <datei.wav> [takte]` (meldet Peak/RMS). Die WAV liegt dann beim User,
  weil tbd als drdr schreibt. Also in `projects/` oder `build/` rendern, nicht ins Scratchpad.
- Musikalisch sinnvolle Werte wählen, eher in kleinen Schritten, und kurz sagen, was geändert wurde.

## Perf-Modus (Claude als Musik-KI)

- Der Entwicklungsmodus ist der Standard. Den Perf-Modus startet man in einer normalen Claude-Sitzung im Projektordner
  mit `/perform` (Skill in `.claude/skills/perform/`). Der Skill steuert dieselbe tbd-Instanz wie der User.
- Der Referenzteil kommt aus `build/tbd --context` (Hilfe, Makros, Plugins mit Parametern, Samples, Projekte) und wird bei
  jedem Aufruf des Skills neu erzeugt, ist also nie veraltet. Neue Befehle müssen deshalb nur im `HELP` stehen.
  `.claude/skills/perform/context.sh` hängt den Live-Zustand (`tb status`) an.
- `allowed-tools` und `disallowed-tools` eines Skills gelten nur bis zur nächsten User-Nachricht, die Regel "keinen Code
  ändern" steht deshalb zusätzlich im Skilltext.

## Entwicklung

- Bedienung der TUI: Strg = Auswahl, Shift = weit springen bzw. beim Ändern von Werten (Alt+Hoch/Runter) auf runde Werte einrasten, Strg+Alt = fein, Alt = Repeat (hoch/runter) und Microtiming
  (links/rechts). PgUp/PgDn = Pattern, Tab = View, Strg+PgUp/PgDn = Log scrollen, Alt+PgDn = Pattern hinter dem aktuellen duplizieren, Alt+PgUp = Pattern löschen (Strg bleibt neutral: nur Auswahl/Scroll), Leertaste = Play/Pause, Strg+Leertaste = Play von vorn (Song-View: ab Loop-Start), x/. = Steps setzen/löschen (Song: Pattern), m/s = Mute/Solo. Die Konsole ist beim Start zu, `^` öffnet sie.
  Zugeklappt steuern die Tasten einen Cursor (`Cur` in `tui.h`, Aktionen `set_key`/`enter_key`/... in `tui.cpp`), unter dem Raster
  erklärt `info_lines()` die Zelle. Auch das erzeugt nur normale Befehle, eine Aktion = eine Zeile. Die Aktionen lesen die Steps
  aus dem zuletzt gezeichneten Frame (`geo_.texts`).

- Build: `make`. Tests: `make test` (`tests/run.sh [unittest-Optionen, z.B. -k lfo]`). Das baut eine Kopie des Baums
  in `$TMPDIR/tty_beats_stage` und startet pro Test einen eigenen `tbd --offline`; `build/` und ein laufendes tbd
  bleiben unberührt. `tests/unit.cpp` prüft Parser und MIDI-Ausgabe der Engine, `tests/test_*.py` den Daemon über
  den Socket (Töne werden gerendert und in der WAV nachgemessen, mit synthetischen Samples).
- Neue Funktion = neuer Test, der die beabsichtigte Funktion (Hilfetext) prüft, nicht den aktuellen Code.
  Schlägt ein Test fehl: erst klären, ob Test oder Code falsch ist.
- `make` in `build/` ist auch bei laufendem tbd sicher: gelinkt wird nach `build/tbd.new`, dann per `mv` (Rename) ersetzt, das laufende
  tbd behält seine alte Datei. Zum Ausprobieren eines Test-Daemons ohne den des Users:
  `TB_SOCKET=/home/drdr/dev/tty_beats/.test.sock build/tbd --offline`
  (der Socket-Pfad muss kürzer als 108 Zeichen sein). Danach `quit`.
  Der User übernimmt Änderungen mit `quit`, `make`, `build/tbd projects/demo.tb`.
- Neue Dateien bekommen `chmod g+rw`. Sonst kann drdr sie wegen der ACL-Maske nicht bearbeiten.
- Leitprinzipien: KISS, YAGNI, DRY. Keine Workarounds für Claudes Testumgebung im Produktcode.
- Der Hilfetext (`HELP` in `src/daemon.cpp`) ist die Spezifikation. Jeder neue Befehl kommt
  dort hinein, denn `help <wort>` und die Hinweise bei Fehlern werden daraus erzeugt.
- Fehler zeigen, was als nächstes kommen kann (`hint_for`). Grundlage sind die Hilfezeilen.
  Platzhalter mit Werteliste (`values()`): `<track> <lfo> <effect> <plugin> <shape> <sample>
  <project> <target> <preset>`. Neue Befehle sollen diese Namen benutzen. Makros können sie über
  `<name:track>` usw. nutzen.
- Der Kern bleibt granular. Komfortbefehle, die sich aus Kernbefehlen zusammensetzen,
  kommen als Makro nach `macros.tb` (Syntax steht im Dateikopf) und nicht in den C++-Code.
- Bei Zeit- und Rate-Werten gilt einheitlich: `1/8`, `1/4d`, `1/8t` sind synchron, `0.3hz` ist frei.
- Spurtypen: sample, synth (das Instrument ist fx[0], dadurch funktionieren Parameter, Locks und LFOs
  ohne Sonderfälle) und midi (JACK-MIDI-Port `midi_out`, verbindet sich beim Start mit dem ersten
  Hardware-MIDI-Port). Die MIDI-Ausgabe lässt sich ohne JACK nur mit einem kleinen Testprogramm prüfen,
  das `Engine::process(..., &MidiOut)` aufruft.
- Patterns und Song: Ein Pattern = die Steps aller Spuren (`TrackModel::steps[i]`, parallel zu `Model::patterns`)
  plus Länge. Nur `track <t> pattern` heißt auch "pattern", gemeint sind dort die Steps der Spur im aktuellen Pattern.
  `Model::song` ordnet jedem Takt höchstens ein Pattern zu; eine Reihe gleicher Takte startet das Pattern an ihrem ersten
  Takt. Die View (`view pattern|song`, F1/F2) liegt im Modell, weil sie bestimmt, was spielt (aktuelles Pattern bzw.
  Song zwischen den Loop-Markern) und was `loop <n>` bedeutet. View, `switch` und `jump` gehören nicht zum Undo.
  Die Maus in der TUI erzeugt nur normale Befehle (`track … step …`, `song set/rm …`), ein Drag = eine Zeile = ein Undo-Schritt.
  `tests/test_tui.py` prüft Tasten und Maus über ein pty.
- Automation: `Model::autos` (Ziel + Punkte in Takten ab 1, Bruchteile erlaubt, echte Einheiten) gilt nur in der Song-View.
  Die Engine setzt pro Block den Basiswert des Ziels (`AutoRT`), Locks klingen darüber, LFOs addieren sich. Befehl `auto`.
  Die Song-View zeigt sie unter den Patterns (`AUTO_H` Zeilen je Automation, `song_body`, `Tui::auto_*`): Klick/Drag setzt und verschiebt Punkte
  (Viertel-Takte, Wert nach Zeile), Rechtsklick löscht, Klick aufs Label = Menü (Shape, clear), `+ automation` = Zielliste (`choices("automation")`).
  Tasten: Cursor auf die Zeile, `x` Punkt, `.`/Entf löschen, Alt+Hoch/Runter Wert (ganze Takte), Enter Menü.
- Steps: `.` Pause, `_` stiller Step (Velocity 0, aber Locks, Choke, LFO-Trigger, Noten-Ende), `o` Ghost (Hit mit dem
  Ghost-Lock der Spur: `TrackModel::ghost_vel` und `ghost`, relativ zum aktuellen Wert, nach den Step-Locks; Enter-Menü
  "ghost lock…"), `x X 1-9` Velocity. Sample-Spuren haben einen Voice-Filter `vcf` (SVF pro Voice, eigene Hüllkurve, Editor-Seite `f`);
  Hüllkurve und Filter sind Ziele für Locks, LFOs und Automation (`attack`, `vcf cutoff`, ...).
- Echtzeit: Der Audio-Thread allokiert nicht. Der Snapshot wird im Control-Thread gebaut und dort nur gelesen,
  `tests/unit.cpp` zählt Allokationen im Audio-Thread und verlangt 0. Keine festen Grenzen, außer wo sie sein müssen
  (Noten pro Step: `MAX_NOTES`, weil eine Spur so viele gleichzeitig hält; `MAX_SONG_BARS`; `MAX_VOICES`).
- Plugins: `plugins/<name>/<name>.cpp` mit der Schnittstelle aus `include/tb_plugin.h`. Mit
  `tb plugin build <name>` wird kompiliert und im laufenden Betrieb getauscht. `tb_param_info::group` (optional) gruppiert
  Parameter: Hat ein Parameter eine Gruppe, bietet das Effekt-Menü "grid…" (`Tui::GridEd`, `fx_grid`): eine Zeile je Gruppe,
  eine Zelle je Parameter, nur Darstellung (Befehle und Namen bleiben). Optional: `title` (Überschrift), `group_active`
  (Punkt vor Gruppen, die klingen; reine Funktion der Parameterwerte). Bisher `poly` und `zerficker`. Das Mausrad bleibt im Grid neutral. Gleichnamige Zellen (`route`, `mix`, `rate` ...) stehen in allen Gruppen in derselben Spalte am Zeilenende,
  die eigenen Parameter einer Gruppe vorn (`Tui::grid_load`); passt das nicht in die Breite, brechen die Zellen einfach um.
  Optional auch `time` (`tb_time`: Position in Beats ab Loop-Start, Tempo, Play-Zustand; vor jedem `process`, damit z. B. ein Gate
  immer an derselben Stelle im Song sitzt). Im Cursor: `m`/`s` auf einem Effekt = Bypass/Solo, Alt+Links/Rechts verschiebt ihn in der Kette.

- Presets: `plugins/<name>/presets/<preset>.pre`, eine Zeile `param=wert` je Parameter (wie im Projekt). Befehl
  `track <t> fx <effect> preset [save|load <name>]` (`cmd_preset`), Platzhalter `<preset>`; im Effekt-Menü "presets…".
  Laden setzt alle Parameter zurück und dann die des Presets, ein Undo-Schritt; Bypass bleibt.

## Geplant, noch nicht umgesetzt (erst auf Ansage des Users)

- Pro Plugin eine `help.txt` (erklärt, was die Parameter tun; Bereiche bleiben im Code).

## Aufbau

- `src/model.*`: Projektmodell, nur Werte
- `src/engine.*`: Echtzeit-Engine, Snapshots, LFOs, Plugin-Host
- `src/daemon.cpp`: Befehle, Hilfe, Undo, Save/Load, Render, Socket
- `src/tui.*`: Terminal-UI (Pattern-View, Song-View, Maus)
- `src/tb.cpp`: dünner Client

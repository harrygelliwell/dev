"""Transport, scripts and number syntax, error handling, the tb client, daemon start/stop."""
import os
import subprocess
import time
import unittest

from tbtest import TbTest, Tbd, ROOT


class Transport(TbTest):
    def test_fresh_project(self):
        s = self.status()
        self.assertEqual((s["bpm"], s["loop_bars"], s["playing"], s["steps_per_bar"]), (120, 1, False, 16))
        self.assertEqual((s["tracks"], s["lfos"], s["master"]["fx"], s["master"]["gain_db"]), ([], [], [], 0))

    def test_status_text(self):
        text = self.ok("status")
        self.assertIn("stopped  120 bpm  loop 1 bar", text)
        self.assertIn("engine offline 48000 Hz", text)
        self.assertIn("master  gain 0 dB", text)

    def test_no_command_is_status(self):
        ok, text = self.d.request()
        self.assertTrue(ok)
        self.assertIn("120 bpm", text)

    def test_play_pause_stop(self):
        self.assertEqual(self.ok("play"), "playing\n")
        self.assertTrue(self.status()["playing"])
        self.assertIn("playing  120 bpm", self.ok("status"))
        self.assertEqual(self.ok("pause"), "paused\n")
        self.assertFalse(self.status()["playing"])
        self.ok("play")
        self.assertEqual(self.ok("stop"), "stopped\n")
        self.assertFalse(self.status()["playing"])

    def test_position_runs_while_playing(self):
        self.ok("tempo 240")  # a 16th takes 62.5 ms
        self.ok("play")
        time.sleep(0.5)
        pos = self.status()["position"]
        self.assertGreater(pos, 3)
        self.assertLess(pos, 12)

    def test_pause_holds_position_and_stop_rewinds(self):
        self.ok("tempo 240")
        self.ok("play")
        time.sleep(0.4)
        self.ok("pause")
        time.sleep(0.1)
        held = self.status()["position"]
        self.assertGreater(held, 1)
        time.sleep(0.3)
        self.assertEqual(self.status()["position"], held)
        self.ok("play")
        time.sleep(0.2)
        self.assertGreater(self.status()["position"], held)
        self.ok("stop")
        time.sleep(0.1)
        self.assertEqual(self.status()["position"], 0)

    def test_rewind_jumps_back(self):
        self.ok("tempo 240")
        self.ok("play")
        time.sleep(0.5)
        before = self.status()["position"]
        self.assertEqual(self.ok("rewind"), "rewound\n")
        time.sleep(0.05)
        self.assertLess(self.status()["position"], before)
        self.assertTrue(self.status()["playing"])

    def test_position_wraps_at_loop_end(self):
        self.ok("tempo 400 ; loop 1")  # 37.5 ms per 16th, a bar is 0.6 s
        self.ok("play")
        for _ in range(8):
            time.sleep(0.15)
            self.assertLess(self.status()["position"], 16)

    def test_transport_is_not_in_the_undo_history(self):
        self.ok("tempo 100")
        self.ok("play")
        self.ok("pause")
        self.ok("rewind")
        self.ok("undo")
        self.assertEqual(self.status()["bpm"], 120)

    def test_tempo(self):
        self.assertEqual(self.ok("tempo 90"), "tempo 90 bpm\n")
        self.assertEqual(self.status()["bpm"], 90)
        self.ok("tempo +=10")
        self.assertEqual(self.status()["bpm"], 100)
        self.ok("tempo -=2.5")
        self.assertEqual(self.status()["bpm"], 97.5)
        self.ok("tempo 125bpm")
        self.assertEqual(self.status()["bpm"], 125)

    def test_tempo_limits(self):
        self.ok("tempo 20")
        self.ok("tempo 999")
        for bad in ["tempo 19", "tempo 1000", "tempo fast", "tempo", "tempo 100foo"]:
            self.err(bad)
        self.assertEqual(self.status()["bpm"], 999)

    def test_loop(self):
        self.assertEqual(self.ok("loop 4"), "loop 4 bars\n")
        self.assertEqual(self.status()["loop_bars"], 4)
        self.assertIn("loop 4 bars", self.ok("status"))
        self.ok("loop +=1")
        self.assertEqual(self.status()["loop_bars"], 5)
        self.ok("loop 64")
        for bad in ["loop 0", "loop 65", "loop many", "loop"]:
            self.err(bad)
        self.assertEqual(self.status()["loop_bars"], 64)


class Scripts(TbTest):
    """Several commands in one request: ';' or newline, quotes, comments - applied atomically."""

    def test_semicolons_and_newlines(self):
        self.ok("tempo 100 ; loop 2")
        self.assertEqual((self.status()["bpm"], self.status()["loop_bars"]), (100, 2))
        self.ok("tempo 90\nloop 3\n")
        self.assertEqual((self.status()["bpm"], self.status()["loop_bars"]), (90, 3))

    def test_comments_and_blank_lines(self):
        self.ok("# a project\n\ntempo 111  # trailing words are ignored\n\n# done\nloop 2\n")
        self.assertEqual((self.status()["bpm"], self.status()["loop_bars"]), (111, 2))

    def test_quotes_keep_spaces_and_special_characters(self):
        self.click("my #click; one.wav")
        self.ok('track add k "my #click; one.wav" ; track k pattern "x... x..."')
        t = self.track("k")
        self.assertEqual(t["pattern"].replace(" ", ""), "x...x...")  # spaces are only layout
        self.assertTrue(t["sample"].endswith("my #click; one.wav"))

    def test_single_quotes(self):
        self.click()
        self.ok("track add k click.wav ; track k pattern 'x . x .'")
        self.assertEqual(self.track("k")["pattern"].replace(" ", ""), "x.x.")

    def test_unterminated_quote(self):
        self.assertIn("unterminated quote", self.err('track add "k click.wav'))

    def test_whole_script_is_one_undo_step(self):
        self.click()
        self.ok("track add a click.wav ; track add b click.wav ; tempo 100")
        self.ok("undo")
        s = self.status()
        self.assertEqual((s["tracks"], s["bpm"]), ([], 120))

    def test_a_failing_command_applies_nothing(self):
        self.click()
        self.err("tempo 100 ; track add a click.wav ; track add b missing.wav ; loop 3")
        s = self.status()
        self.assertEqual((s["bpm"], s["tracks"], s["loop_bars"]), (120, [], 1))
        self.err("undo")  # and it left no history

    def test_error_in_earlier_command_stops_the_script(self):
        self.err("tempo 5 ; loop 3")
        self.assertEqual(self.status()["loop_bars"], 1)

    def test_commands_see_the_changes_before_them(self):
        self.click()
        self.ok("track add a click.wav ; track a gain -3 ; track a pan 0.5")
        t = self.track("a")
        self.assertEqual((t["gain_db"], t["pan"]), (-3, 0.5))


class Numbers(TbTest):
    """Units and relative forms on any number: -6dB, 2k, +=3, -=1.5."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav")

    def test_units(self):
        self.ok("track a gain -6dB")
        self.assertEqual(self.track("a")["gain_db"], -6)
        self.ok("track a pitch 3st")
        self.assertEqual(self.track("a")["pitch"], 3)
        self.ok("track a gain 2k")
        self.assertEqual(self.track("a")["gain_db"], 2000)

    def test_relative(self):
        self.ok("track a gain -6")
        self.ok("track a gain +=3")
        self.assertEqual(self.track("a")["gain_db"], -3)
        self.ok("track a gain -=1.5")
        self.assertEqual(self.track("a")["gain_db"], -4.5)

    def test_not_a_number(self):
        self.assertIn("not a number", self.err("track a gain loud"))
        self.assertIn("unknown unit", self.err("track a gain 3foo"))
        self.assertEqual(self.track("a")["gain_db"], 0)

    def test_pan_and_pitch_are_clamped(self):
        self.ok("track a pan 3")
        self.assertEqual(self.track("a")["pan"], 1)
        self.ok("track a pan -3")
        self.assertEqual(self.track("a")["pan"], -1)
        self.ok("track a pitch 100")
        self.assertEqual(self.track("a")["pitch"], 48)
        self.ok("track a pitch -100")
        self.assertEqual(self.track("a")["pitch"], -48)

    def test_master_gain(self):
        self.assertEqual(self.ok("master gain -3"), "master gain -3 dB\n")
        self.assertEqual(self.status()["master"]["gain_db"], -3)
        self.ok("master gain +=1")
        self.assertEqual(self.status()["master"]["gain_db"], -2)
        self.err("master volume 3")
        self.assertEqual(self.ok("master gain"), "master gain -2 dB\n")  # without a value: shows it
        self.assertEqual(self.status()["master"]["gain_db"], -2)


class Errors(TbTest):
    def test_unknown_command(self):
        self.assertIn("unknown command 'bogus'", self.err("bogus"))
        self.assertIn("120 bpm", self.ok("status"))  # the daemon lives on

    def test_missing_arguments_say_what_is_missing(self):
        self.assertIn("missing", self.err("track"))
        self.assertIn("missing", self.err("lfo"))
        self.assertIn("missing", self.err("render"))

    def test_error_shows_what_could_follow(self):
        self.click()
        self.ok("track add kick click.wav")
        text = self.err("track nosuch gain 1")
        self.assertIn("no track 'nosuch'", text)
        text = self.err("track kick")
        self.assertIn("gain", text)
        self.assertIn("pattern", text)

    def test_errors_do_not_change_anything(self):
        self.click()
        self.ok("track add a click.wav x...")
        before = self.ok("status json")
        for bad in ["track a gain loud", "track a pan x", "track a fx add nosuch", "track a step 99 x", "lfo add a"]:
            self.err(bad)
        self.assertEqual(self.ok("status json").replace('"peak_db":null', ""), before.replace('"peak_db":null', ""))


class Help(TbTest):
    def test_help_lists_the_sections(self):
        text = self.ok("help")
        for section in ["transport", "tracks", "insert effects", "lfos", "plugins", "project", "macros"]:
            self.assertIn(section, text)

    def test_every_command_in_help_exists(self):
        text = self.ok("help")
        for w in ["play", "stop", "pause", "rewind", "tempo", "loop", "status", "track", "master", "samples", "lfo",
                  "plugin", "undo", "redo", "save", "load", "render", "quit"]:
            self.assertRegex(text, rf"(?m)^  (\w+ \| )*{w}\b", f"{w} is not documented")
            if w != "quit":
                self.assertNotIn("unknown command", self.run_cmd(w)[1], f"'{w}' is in the help but not a command")

    def test_help_word_filters(self):
        text = self.ok("help choke")
        self.assertIn("choke <group>", text)
        self.assertNotIn("lfo add", text)
        self.assertIn("lfo add", self.ok("help lfo"))

    def test_help_t_means_track(self):
        self.assertEqual(self.ok("help t"), self.ok("help track"))

    def test_help_unknown_word(self):
        self.assertIn("no help for 'zzzz'", self.ok("help zzzz"))

    def test_help_includes_macros(self):
        self.assertIn("sidechain", self.ok("help"))
        self.assertIn("ducks the gain", self.ok("help sidechain"))


class Daemon(unittest.TestCase):
    """Starting, stopping, a second instance, the project argument."""

    def make(self):
        import shutil
        import tempfile
        from tbtest import short_tmp
        tmp = tempfile.mkdtemp(prefix="tb", dir=short_tmp())
        self.addCleanup(shutil.rmtree, tmp, True)
        d = Tbd(tmp)
        self.addCleanup(d.stop)
        return d

    def test_quit_stops_the_daemon_and_removes_the_socket(self):
        d = self.make()
        d.start()
        self.assertTrue(os.path.exists(d.sock))
        ok, text = d.request("quit")
        self.assertTrue(ok)
        self.assertEqual(d.proc.wait(5), 0)
        self.assertFalse(os.path.exists(d.sock))

    def test_second_daemon_on_the_same_socket_refuses(self):
        d = self.make()
        d.start()
        p = subprocess.run([os.path.join(d.root, "build/tbd"), "--offline"], env=dict(os.environ, TB_SOCKET=d.sock),
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 1)
        self.assertIn("already running", p.stderr)
        self.assertTrue(d.request("status")[0])  # the first one is unharmed

    def test_socket_path_too_long(self):
        d = self.make()
        p = subprocess.run([os.path.join(d.root, "build/tbd"), "--offline"],
                           env=dict(os.environ, TB_SOCKET="/tmp/" + "x" * 200), capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 1)
        self.assertIn("too long", p.stderr)

    def test_help_option(self):
        d = self.make()
        p = subprocess.run([os.path.join(d.root, "build/tbd"), "--help"], capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0)
        self.assertIn("usage: tbd", p.stdout)

    def test_project_argument_is_loaded_at_start(self):
        d = self.make()
        with open(os.path.join(d.work, "start.tb"), "w") as f:
            f.write("tempo 133\nloop 2\n")
        d.start(os.path.join(d.work, "start.tb"))
        ok, text = d.request("status json")
        self.assertIn('"bpm":133', text)
        self.assertIn('"loop_bars":2', text)

    def test_project_argument_by_name(self):
        d = self.make()
        with open(os.path.join(d.root, "projects", "song.tb"), "w") as f:
            f.write("tempo 144\n")
        d.start("projects/song.tb")
        self.assertIn('"bpm":144', d.request("status json")[1])

    def test_broken_project_argument_still_starts(self):
        d = self.make()
        d.start("missing.tb")
        self.assertTrue(d.request("status")[0])


class Client(TbTest):
    """The tb command line client."""

    def tb(self, *args, stdin=None, env=None, cwd=None):
        e = dict(os.environ, TB_SOCKET=self.d.sock)
        e.update(env or {})
        return subprocess.run([os.path.join(ROOT, "build/tb"), *args], input=stdin, capture_output=True, text=True,
                              cwd=cwd or self.work, env=e, timeout=60)

    def test_reply_goes_to_stdout_with_exit_0(self):
        p = self.tb("tempo", "101")
        self.assertEqual((p.returncode, p.stdout, p.stderr), (0, "tempo 101 bpm\n", ""))

    def test_errors_go_to_stderr_with_exit_1(self):
        p = self.tb("tempo", "5")
        self.assertEqual(p.returncode, 1)
        self.assertEqual(p.stdout, "")
        self.assertIn("out of range", p.stderr)

    def test_no_arguments_is_status(self):
        p = self.tb()
        self.assertEqual(p.returncode, 0)
        self.assertIn("120 bpm", p.stdout)

    def test_one_argument_with_semicolons_is_a_script(self):
        self.assertEqual(self.tb("tempo 90 ; loop 2").returncode, 0)
        s = self.status()
        self.assertEqual((s["bpm"], s["loop_bars"]), (90, 2))

    def test_words_as_separate_arguments(self):
        self.click()
        self.assertEqual(self.tb("track", "add", "k", "click.wav", "x...").returncode, 0)
        self.assertEqual(self.track("k")["pattern"], "x...")

    def test_script_from_stdin(self):
        p = self.tb("-", stdin="# project\ntempo 140\nloop 3\n")
        self.assertEqual(p.returncode, 0)
        s = self.status()
        self.assertEqual((s["bpm"], s["loop_bars"]), (140, 3))

    def test_stdin_script_is_atomic(self):
        p = self.tb("-", stdin="tempo 140\nloop 99\n")
        self.assertEqual(p.returncode, 1)
        self.assertEqual(self.status()["bpm"], 120)

    def test_relative_paths_are_relative_to_the_clients_directory(self):
        self.click()
        sub = os.path.join(self.work, "sub")
        os.mkdir(sub)
        os.rename(os.path.join(self.work, "click.wav"), os.path.join(sub, "c.wav"))
        self.assertEqual(self.tb("track add k c.wav", cwd=sub).returncode, 0)
        self.assertEqual(self.tb("render out.wav", cwd=sub).returncode, 0)
        self.assertTrue(os.path.exists(os.path.join(sub, "out.wav")))
        self.assertFalse(os.path.exists(os.path.join(self.work, "out.wav")))

    def test_no_daemon(self):
        p = self.tb("status", env={"TB_SOCKET": os.path.join(self.tmp, "nobody")})
        self.assertEqual(p.returncode, 2)
        self.assertIn("is tbd running?", p.stderr)


if __name__ == "__main__":
    unittest.main()

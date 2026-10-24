"""macros.tb: patterns, placeholders, defaults, hot reload, errors - and the hints that tell what may come next."""
import os
import time

from tbtest import TbTest


class MacroTest(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav ; track add b click.wav")

    def macros(self, text):
        path = os.path.join(self.root, "macros.tb")
        before = os.stat(path).st_mtime_ns
        with open(path, "w") as f:
            f.write(text)
        if os.stat(path).st_mtime_ns == before:  # make sure a change is seen
            os.utime(path, ns=(before + 10 ** 6, before + 10 ** 6))


class Macros(MacroTest):
    def test_a_macro_runs_its_commands(self):
        self.macros("macro track <t:track> hello [db=-3]\n    track $t gain $db\n    track $t pan 0.5\nend\n")
        self.ok("track a hello")
        t = self.track("a")
        self.assertEqual((t["gain_db"], t["pan"]), (-3, 0.5))

    def test_optional_values_can_be_given(self):
        self.macros("macro track <t:track> hello [db=-3]\n    track $t gain $db\nend\n")
        self.ok("track b hello -9")
        self.assertEqual(self.track("b")["gain_db"], -9)
        self.assertEqual(self.track("a")["gain_db"], 0)

    def test_the_macro_is_one_undo_step(self):
        self.macros("macro track <t:track> hello\n    track $t gain -3\n    track $t pan 0.5\nend\n")
        self.ok("track a hello")
        self.ok("undo")
        self.assertEqual((self.track("a")["gain_db"], self.track("a")["pan"]), (0, 0))

    def test_literal_words_must_match(self):
        self.macros("macro track <t:track> hello\n    track $t gain -3\nend\n")
        self.err("track a hellp")
        self.err("track a hello there")  # too many words
        self.assertEqual(self.track("a")["gain_db"], 0)

    def test_the_macro_with_most_literal_words_wins(self):
        self.macros("macro track <t> <what>\n    track $t gain -1\nend\n"
                    "macro track <t> special\n    track $t gain -2\nend\n")
        self.ok("track a special")
        self.assertEqual(self.track("a")["gain_db"], -2)
        self.ok("track a other")
        self.assertEqual(self.track("a")["gain_db"], -1)

    def test_a_macro_can_use_a_macro(self):
        self.macros("macro track <t:track> inner\n    track $t gain -4\nend\n"
                    "macro track <t:track> outer\n    track $t inner\n    track $t pan 1\nend\n")
        self.ok("track a outer")
        self.assertEqual((self.track("a")["gain_db"], self.track("a")["pan"]), (-4, 1))

    def test_recursion_is_stopped(self):
        self.macros("macro track <t:track> loop\n    track $t loop\nend\n")
        self.assertIn("nested too deep", self.err("track a loop"))

    def test_a_failing_line_fails_the_whole_macro_and_says_where(self):
        self.macros("macro track <t:track> bad\n    track $t gain -5\n    track $t nosuchprop 1\nend\n")
        text = self.err("track a bad")
        self.assertIn("(in macro line: track a nosuchprop 1)", text)
        self.assertEqual(self.track("a")["gain_db"], 0)  # the first line is rolled back

    def test_a_minus_ignores_the_errors_of_a_line(self):
        self.macros("macro track <t:track> tidy\n    -lfo rm nosuchlfo\n    track $t gain -5\nend\n")
        self.ok("track a tidy")
        self.assertEqual(self.track("a")["gain_db"], -5)

    def test_unknown_variable(self):
        self.macros("macro track <t:track> oops\n    track $t gain $nope\nend\n")
        self.assertIn("unknown $nope", self.err("track a oops"))

    def test_several_commands_on_a_line(self):
        self.macros("macro track <t:track> two\n    track $t gain -2 ; track $t pan 1\nend\n")
        self.ok("track a two")
        self.assertEqual((self.track("a")["gain_db"], self.track("a")["pan"]), (-2, 1))

    def test_macros_can_start_with_their_own_word(self):
        self.macros("macro duck <t:track>\n    track $t gain -12\nend\n")
        self.ok("duck a")
        self.assertEqual(self.track("a")["gain_db"], -12)

    def test_the_shipped_sidechain_macros_exist(self):
        text = self.ok("help sidechain")
        self.assertIn("track <src:track> sidechain <dst:track> [db=-10] [length=1/8]", text)
        self.assertIn("track <src:track> sidechain <dst:track> off", text)


class MacroFile(MacroTest):
    def test_changes_are_picked_up_without_a_restart(self):
        self.err("track a hello")
        self.macros("macro track <t:track> hello\n    track $t gain -3\nend\n")
        self.ok("track a hello")
        self.assertEqual(self.track("a")["gain_db"], -3)
        self.macros("macro track <t:track> hello\n    track $t gain -7\nend\n")
        self.ok("track a hello")
        self.assertEqual(self.track("a")["gain_db"], -7)
        self.macros("")
        self.err("track a hello")

    def test_a_broken_file_keeps_the_old_macros_and_warns(self):
        self.macros("macro track <t:track> hello\n    track $t gain -3\nend\n")
        self.ok("track a hello")
        self.macros("macro track <t:track> hello\n    track $t gain -9\n")  # no end
        ok, text = self.run_cmd("track b hello")
        self.assertTrue(ok)
        self.assertIn("warning: macros.tb: missing 'end' (old macros kept)", text)
        self.assertEqual(self.track("b")["gain_db"], -3)  # the old one ran
        ok, text = self.run_cmd("status")
        self.assertNotIn("warning", text)  # said once, until the file changes again
        self.macros("macro track <t:track> hello\n    track $t gain -9\nend\n")
        self.ok("track b hello")
        self.assertEqual(self.track("b")["gain_db"], -9)

    def test_syntax_errors_name_the_line(self):
        for text, want in [("end\n", "macros.tb:1: 'end' without 'macro'"),
                           ("track a gain 1\n", "macros.tb:1: command outside a macro"),
                           ("macro track <t> x\n  a\nmacro track <t> y\nend\n", "macros.tb:3: missing 'end'")]:
            self.macros(text)
            ok, out = self.run_cmd("status")
            self.assertIn(want, out)

    def test_comments_describe_the_macro_below(self):
        self.macros("# makes things quieter\n# a lot\nmacro track <t:track> hush\n    track $t gain -20\nend\n\n"
                    "# stray comment\n\nmacro track <t:track> other\n    track $t gain -1\nend\n")
        text = self.ok("help hush")
        self.assertIn("makes things quieter a lot", text)
        self.assertNotIn("stray", self.ok("help other"))

    def test_the_file_may_be_missing(self):
        os.remove(os.path.join(self.root, "macros.tb"))
        self.ok("status")
        self.assertNotIn("ducks the gain", self.ok("help"))


class Hints(TbTest):
    """An incomplete or wrong command shows what could come next."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add kick click.wav ; track add snare click.wav ; lfo add wobble ; track kick fx add filter")

    def words(self, text):
        return {l.split()[0] for l in text.splitlines() if l.startswith("  ") and l.split()}

    def test_a_track_is_expected(self):
        text = self.err("track")
        self.assertTrue({"kick", "snare"} <= self.words(text), text)

    def test_after_a_track_come_its_properties(self):
        text = self.err("track kick")
        for p in ["gain", "pan", "pitch", "pattern", "step", "choke", "fx"]:
            self.assertIn(p, text)

    def test_a_wrong_track_name_lists_the_tracks(self):
        text = self.err("track snar gain 1")
        self.assertIn("no track 'snar'", text)
        self.assertTrue({"kick", "snare"} <= self.words(text), text)

    def test_effects_of_that_track(self):
        text = self.err("track kick fx rm")
        self.assertIn("filter", text)

    def test_lfo_targets_are_listed(self):
        text = self.err("lfo wobble to")
        self.assertTrue({"kick", "snare", "master", "wobble"} <= self.words(text), text)
        text = self.err("lfo wobble to kick")
        self.assertTrue({"gain", "pan", "pitch", "filter(1)"} <= self.words(text), text)
        text = self.err("lfo wobble to kick filter")
        self.assertIn("cutoff", text)
        self.assertIn("20..20000 Hz", text)

    def test_lfo_properties(self):
        text = self.err("lfo wobble")
        for p in ["shape", "rate", "depth", "phase", "reset", "trigger", "oneshot", "polarity", "to", "unmap"]:
            self.assertIn(p, text)

    def test_shapes_are_listed(self):
        text = self.err("lfo add x wobbly")
        self.assertIn("sawdown", text)

    def test_plugins_are_listed(self):
        text = self.err("track kick fx add")
        for p in ["comp", "delay", "filter"]:
            self.assertIn(p, text)

    def test_samples_play_lists_samples(self):
        self.assertIn("kick.wav", self.err("samples play"))

    def test_a_macro_shows_up_in_hints(self):
        text = self.err("track kick sidechain")
        self.assertIn("sidechain", text)
        self.assertTrue({"kick", "snare"} <= self.words(text), text)

    def test_the_hint_does_not_hide_the_message(self):
        text = self.err("track kick pan loud")
        self.assertTrue(text.startswith("error: not a number: 'loud'"), text)

"""render, and the sample audition."""
import os
import re

from tbtest import TbTest, SR, Wav, db, step_frames, write_wav

STEP = int(step_frames())
BAR = 16 * STEP


class Render(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav X" + "." * 15)

    def test_the_file_is_24_bit_stereo_at_the_engines_rate(self):
        w, _ = self.render()
        self.assertEqual((w.format, w.channels, w.rate, w.bits), (1, 2, SR, 24))

    def test_default_length_is_the_loop(self):
        self.assertEqual(self.render()[0].n, BAR)
        self.ok("loop 3")
        self.assertEqual(self.render()[0].n, 3 * BAR)

    def test_length_in_bars(self):
        self.assertEqual(self.render(2)[0].n, 2 * BAR)
        self.assertEqual(self.render(1, "one.wav")[0].n, BAR)

    def test_length_follows_the_tempo(self):
        self.ok("tempo 60")
        self.assertEqual(self.render()[0].n, 2 * BAR)
        self.ok("tempo 240")
        self.assertEqual(self.render()[0].n, BAR // 2)

    def test_the_pattern_goes_on_past_the_loop(self):
        w, _ = self.render(3)
        self.assertEqual(len(w.onsets()), 3)

    def test_reply(self):
        _, text = self.render(2)
        self.assertRegex(text, rf"^rendered {re.escape(self.work)}/out\.wav: 2 bars, 4 s, peak -6 dBFS, rms -\d+\.\d dBFS\n$")

    def test_reply_matches_the_file(self):
        w, text = self.render()
        peak = float(re.search(r"peak (-?[\d.]+) dBFS", text).group(1))
        rms = float(re.search(r"rms (-?[\d.]+) dBFS", text).group(1))
        self.assertAlmostEqual(peak, db(w.peak()), delta=0.06)
        calc = (sum(x * x for x in w.L) + sum(x * x for x in w.R)) / (2 * w.n)
        self.assertAlmostEqual(rms, db(calc ** 0.5), delta=0.06)

    def test_silence(self):
        self.ok("track a mute")
        w, text = self.render()
        self.assertEqual(w.peak(), 0)
        self.assertIn("peak -inf dBFS", text)
        self.assertNotIn("CLIPPING", text)

    def test_an_empty_project_renders_silence(self):
        self.ok("track rm a")
        self.assertEqual(self.render()[0].peak(), 0)

    def test_clipping_is_reported(self):
        self.ok("track a gain 12")
        _, text = self.render()
        self.assertIn("(CLIPPING)", text)
        self.ok("track a gain -6")
        self.assertNotIn("CLIPPING", self.render()[1])

    def test_relative_paths_are_relative_to_where_the_command_comes_from(self):
        sub = os.path.join(self.tmp, "sub")
        os.mkdir(sub)
        ok, text = self.d.request("render", "r.wav", cwd=sub)
        self.assertTrue(ok, text)
        self.assertTrue(os.path.exists(os.path.join(sub, "r.wav")))
        self.assertFalse(os.path.exists(os.path.join(self.work, "r.wav")))

    def test_absolute_paths(self):
        path = os.path.join(self.tmp, "abs.wav")
        self.ok(f"render {path}")
        self.assertEqual(Wav(path).n, BAR)

    def test_an_unwritable_path(self):
        self.assertIn("cannot write", self.err("render /nonexistent/dir/x.wav"))

    def test_bars_must_be_positive(self):
        for bad in ["0", "-1", "abc"]:
            self.err(f"render x.wav {bad}")
        self.assertFalse(os.path.exists(os.path.join(self.work, "x.wav")))

    def test_missing_file_name(self):
        self.assertIn("missing file.wav", self.err("render"))

    def test_it_renders_what_the_same_batch_changed(self):
        self.ok("track a gain -20 ; render q.wav")
        quiet = Wav(os.path.join(self.work, "q.wav")).peak()
        self.assertLess(quiet, 0.1)
        self.assertEqual(self.track("a")["gain_db"], -20)

    def test_a_failing_batch_does_not_change_the_project(self):
        self.err("track a gain -20 ; render /nonexistent/x.wav")
        self.assertEqual(self.track("a")["gain_db"], 0)

    def test_it_does_not_touch_the_transport_or_the_history(self):
        self.ok("tempo 100")
        before = self.status()
        self.render(2)
        s = self.status()
        self.assertEqual((s["playing"], s["position"], s["bpm"]), (False, 0, 100))
        self.ok("undo")
        self.assertEqual(self.status()["bpm"], 120)

    def test_rendering_while_playing_leaves_playback_alone(self):
        self.ok("tempo 240 ; play")
        self.render(2)
        self.assertTrue(self.status()["playing"])
        self.assertGreater(self.status()["position"], 0)

    def test_every_render_is_the_same(self):
        self.ok("loop 4")
        self.ok("track add b click.wav " + "x{50%}" * 16)
        self.ok("lfo add w random 1/4 ; lfo w to a gain -6")
        self.ok("render 1.wav ; render 2.wav")
        with open(os.path.join(self.work, "1.wav"), "rb") as f1, open(os.path.join(self.work, "2.wav"), "rb") as f2:
            self.assertEqual(f1.read(), f2.read())

    def test_render_does_not_include_the_audition(self):
        self.ok("samples play kick.wav")
        self.assertEqual(self.render()[0].onsets()[0], 0)
        self.assertEqual(len(self.render()[0].onsets()), 1)

    def test_the_start_is_the_start_of_the_loop_not_the_playhead(self):
        self.ok("tempo 240 ; play")
        import time
        time.sleep(0.3)
        w, _ = self.render(1)
        self.assertEqual(w.onsets()[0], 0)

    def test_render_with_a_missing_sample_file(self):
        write_wav(os.path.join(self.work, "gone.wav"), [0.1] * 100)
        self.ok("track add g gone.wav x...")
        os.remove(os.path.join(self.work, "gone.wav"))
        self.render()  # the sample is in memory: nothing breaks


class Samples(TbTest):
    def test_list(self):
        text = self.ok("samples")
        names = text.splitlines()
        self.assertIn("kick.wav", names)
        self.assertIn("snare.wav", names)
        self.assertEqual(names, sorted(names))
        self.assertEqual(text, self.ok("samples list"))
        self.assertEqual(text, self.ok("sample"))
        self.assertEqual(text, self.ok("sample list"))

    def test_audition(self):
        self.assertEqual(self.ok("samples play kick.wav"), "preview kick.wav\n")
        self.assertEqual(self.ok("samples stop"), "preview stopped\n")

    def test_audition_aliases(self):
        self.ok("sample play kick.wav")
        self.ok("play sample kick.wav")
        self.ok("sample stop")
        self.ok("stop sample")
        self.assertIn("usage", self.err("play something"))
        self.assertIn("usage", self.err("stop something"))

    def test_audition_of_your_own_file(self):
        self.click()
        text = self.ok("samples play click.wav")
        self.assertIn("click.wav", text)

    def test_audition_errors(self):
        self.assertIn("sample not found", self.err("samples play nothere.wav"))
        self.assertIn("missing sample file", self.err("samples play"))
        self.assertIn("usage: samples", self.err("samples frobnicate"))

    def test_audition_does_not_start_the_transport(self):
        self.ok("samples play kick.wav")
        self.assertFalse(self.status()["playing"])
        self.assertIn("nothing to undo", self.err("undo"))

    def test_play_alone_is_still_the_transport(self):
        self.assertEqual(self.ok("play"), "playing\n")
        self.assertEqual(self.ok("stop"), "stopped\n")

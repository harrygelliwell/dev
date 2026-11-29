"""Editing patterns in place: bar and step (positions and ranges), and parameter locks."""
import os

from tbtest import TbTest, step_frames, write_wav

STEP = step_frames()


class Bars(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("loop 4")

    def pattern(self, name="k"):
        return self.track(name)["pattern"].replace(" ", "")

    def test_replace_one_bar(self):
        self.ok("track add k click.wav x...")
        self.ok("track k bar 3 X.X.X.X.X.X.X.X.")
        self.assertEqual(self.pattern(), "x..." * 8 + "X.X.X.X.X.X.X.X." + "x..." * 4)
        w, _ = self.render()
        self.assertEqual(len(w.onsets()), 8 + 8 + 4)

    def test_reply(self):
        self.ok("track add k click.wav x...")
        self.assertEqual(self.ok("track k bar 2 xxxx"), "k bar 2 set, pattern 64 steps\n")

    def test_the_pattern_is_unrolled_to_the_loop_length_first(self):
        self.ok("track add k click.wav x.")
        self.ok("track k bar 4 X")
        self.assertEqual(self.pattern(), "x." * 24 + "X" * 16)

    def test_a_short_bar_repeats_within_the_bar(self):
        self.ok("track add k click.wav ................")
        self.ok("track k bar 2 x.")
        self.assertEqual(self.pattern()[16:32], "x." * 8)

    def test_bar_must_be_inside_the_loop(self):
        self.ok("track add k click.wav x...")
        self.assertIn("bar outside the loop (1..4)", self.err("track k bar 5 xxxx"))
        self.err("track k bar 0 xxxx")
        self.err("track k bar")
        self.assertEqual(self.pattern(), "x...")

    def test_a_bar_has_at_most_16_steps(self):
        self.ok("track add k click.wav x...")
        self.assertIn("1..16 steps", self.err("track k bar 1 " + "x" * 17))
        self.err("track k bar 1")

    def test_bad_steps_in_a_bar(self):
        self.ok("track add k click.wav x...")
        self.assertIn("bad pattern char", self.err("track k bar 1 x.z."))

    def test_a_free_track_has_no_bars(self):
        self.ok("track add free f click.wav x...")
        self.assertIn("no bars", self.err("track f bar 1 x"))


class Steps(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("loop 2")
        self.ok("track add k click.wav " + "." * 32)

    def hits(self):
        return [round(o / STEP) for o in self.render()[0].onsets()]

    def test_by_number(self):
        self.assertEqual(self.ok("track k step 5 x"), "k step 1.2.1 = x\n")
        self.assertEqual(self.hits(), [4])

    def test_by_position(self):
        # bar.beat.16th: 1.2.3 = step 7, 2.3.1 = step 25
        self.ok("track k step 1.2.3 x")
        self.ok("track k step 2.3.1 X")
        self.assertEqual(self.hits(), [6, 24])

    def test_first_and_last(self):
        self.ok("track k step 1 x")
        self.ok("track k step 2.4.4 x")
        self.assertEqual(self.hits(), [0, 31])

    def test_short_form(self):
        self.ok("t k s 3 x")
        self.assertEqual(self.hits(), [2])

    def test_a_step_can_carry_modifiers(self):
        self.ok("track k step 5 x[2]")
        w = self.render()[0]
        self.assertEqual(len(w.onsets()), 2)
        self.ok("track k step 9 x~20")
        self.assertEqual(len(self.render()[0].onsets()), 3)

    def test_a_nudge_does_not_swallow_the_velocity_step_behind_it(self):
        self.ok("track k pattern x3...")
        self.ok("track k step 1 x~1")
        self.assertIn("3...", self.ok("track k pattern"))
        self.assertEqual(self.ok("track k step 2").split()[-1], "3")

    def test_counts_take_whole_numbers(self):
        self.assertIn("whole numbers", self.err("loop 2.7"))
        self.assertIn("whole numbers", self.err("render x.wav 1.5"))
        self.assertIn("whole numbers", self.err("track k choke 1.5"))
        self.assertIn("loop 3 bars", self.ok("loop 3"))

    def test_a_step_can_be_cleared(self):
        self.ok("track k step 5 x ; track k step 9 x")
        self.ok("track k step 5 .")
        self.assertEqual(self.hits(), [8])

    def test_range_by_numbers(self):
        self.ok("track k step 5-12 x")
        self.assertEqual(self.hits(), list(range(4, 12)))

    def test_range_by_positions(self):
        self.ok("track k step 1.2.3-2.1.1 x")
        self.assertEqual(self.hits(), list(range(6, 17)))  # 1.2.3 .. 2.1.1 = steps 7 .. 17

    def test_range_end_replaces_the_last_parts(self):
        # 1.2.3-5: the end is 1.2.5 = 1.3.1 (carries), i.e. steps 7..9
        self.assertEqual(self.ok("track k step 1.2.3-5 x"), "k step 1.2.3-1.3.1 = x\n")
        self.assertEqual(self.hits(), [6, 7, 8])

    def test_range_reply(self):
        self.assertEqual(self.ok("track k step 1.1.1-4.4 x"), "k step 1.1.1-1.4.4 = x\n")

    def test_clearing_a_range(self):
        self.ok("track k step 1-32 x")
        self.ok("track k step 5-28 .")
        self.assertEqual(self.hits(), [0, 1, 2, 3, 28, 29, 30, 31])

    def test_show(self):
        self.ok("track k step 5 X")
        text = self.ok("track k step 5")
        self.assertRegex(text, r"1\.2\.1\s+X")
        text = self.ok("track k step 4-6")
        self.assertEqual(len(text.strip().splitlines()), 3)
        self.assertRegex(text.splitlines()[1], r"1\.2\.1\s+X")
        self.assertRegex(text.splitlines()[0], r"1\.1\.4\s+\.")

    def test_show_is_not_an_edit(self):
        self.ok("track k step 5 x")
        self.ok("track k step 5")
        self.ok("undo")
        self.assertEqual(self.hits(), [])

    def test_bad_positions(self):
        for bad in ["0", "33", "1.5.1", "1.1.5", "2.1", "abc", "5-3", "1.1.1-", "-5", "1.0.1", "99.1.1", "1..1"]:
            text = self.err(f"track k step {bad} x")
            self.assertTrue("position" in text, f"{bad}: {text}")
        self.assertEqual(self.hits(), [])

    def test_bad_step_text(self):
        self.err("track k step 5 z")

    def test_a_loop_track_with_a_short_pattern_is_unrolled_by_step(self):
        self.ok("track add s click.wav x...")
        self.ok("track s step 17 X")
        self.assertEqual(self.track("s")["pattern"].replace(" ", ""), "x..." * 4 + "X..." + "x..." * 3)

    def test_a_free_track_is_not_unrolled(self):
        self.ok("track add free f click.wav x...")
        self.ok("track f step 2 X")
        self.assertEqual(self.track("f")["pattern"], "xX..")
        self.err("track f step 5 x")


class Locks(TbTest):
    """track step <pos> <param> <value>: from that step's hit until the track's next hit."""

    def setUp(self):
        super().setUp()
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 5000)
        self.ok("track add k long.wav X...X...X...X...")  # every 4th step, 0.4 at full velocity

    def level(self, w, step, off=1000, n=800):
        return w.mean(step * STEP + off, step * STEP + off + n)

    def test_gain_lock_affects_only_that_hit(self):
        self.assertEqual(self.ok("track k step 5 gain -6"), "k step 1.2.1 gain = -6\n")
        w = self.render()[0]
        self.assertAlmostEqual(self.level(w, 0), 0.4, places=3)
        self.assertAlmostEqual(self.level(w, 4), 0.4 * 10 ** (-6 / 20), places=3)
        self.assertAlmostEqual(self.level(w, 8), 0.4, places=3)  # the next hit is back to normal

    def test_the_lock_lasts_until_the_next_hit(self):
        # a sample longer than the gap to the next hit: the locked value holds all the way
        write_wav(os.path.join(self.work, "long2.wav"), [0.4] * 20000)
        self.ok("track k mute")
        self.ok("track add j long2.wav X...X...X...X...")
        self.ok("track j step 5 gain -12")
        w = self.render()[0]
        low = 0.4 * 10 ** (-12 / 20)
        self.assertAlmostEqual(self.level(w, 0, 15000, 1000), 0.4, places=3)
        self.assertAlmostEqual(self.level(w, 4, 1000, 1000), low, places=3)
        self.assertAlmostEqual(self.level(w, 4, 15000, 1000), low, places=3)  # 3 steps later, still locked
        self.assertAlmostEqual(self.level(w, 8, 1000, 1000), 0.4, places=3)  # the next hit ends it

    def test_pan_lock(self):
        self.ok("track k step 5 pan -1")
        w = self.render()[0]
        self.assertGreater(w.mean(4 * STEP + 2000, 4 * STEP + 3000, "L"), 0.3)
        self.assertEqual(w.mean(4 * STEP + 2000, 4 * STEP + 3000, "R"), 0)
        self.assertGreater(w.mean(8 * STEP + 2000, 8 * STEP + 3000, "R"), 0.3)

    def test_pitch_lock(self):
        self.ok("track k step 5 pitch 12")
        w = self.render()[0]
        self.assertAlmostEqual(w.active_frames(0.01) - 3 * 5000, 2500, delta=5)  # 3 normal hits, one half as long

    def test_lock_on_a_step_without_a_hit_is_inert(self):
        self.ok("track k step 2 gain -20")
        w = self.render()[0]
        for s in (0, 4, 8, 12):
            self.assertAlmostEqual(self.level(w, s), 0.4, places=3)

    def test_lock_unrolls_the_pattern_to_the_loop_length(self):
        self.ok("track add s long.wav X.")
        self.ok("track s step 3 gain -6")
        self.assertEqual(self.track("s")["pattern"], "X." * 8)

    def test_conditional_lock(self):
        # the unrolled pattern is 4 bars long, so {2} (every 2nd pass) is every 2nd loop
        self.ok("loop 4")
        self.ok("track k pattern X...")
        self.ok("track k step 1 gain -12 {2}")
        w = self.render(8)[0]
        low = 0.4 * 10 ** (-12 / 20)
        self.assertAlmostEqual(self.level(w, 0), 0.4, places=3)  # first loop: no lock
        self.assertAlmostEqual(self.level(w, 64), low, places=3)  # second loop: locked
        self.assertAlmostEqual(self.level(w, 68), 0.4, places=3)  # the next hit is normal again

    def test_lock_on_effect_param(self):
        self.ok("track k fx add gain gain=0")
        self.ok("track k step 5 gain gain -12")
        w = self.render()[0]
        self.assertAlmostEqual(self.level(w, 0, 3500, 1000), 0.4, places=2)
        self.assertAlmostEqual(self.level(w, 4, 3500, 1000), 0.4 * 10 ** (-12 / 20), places=2)

    def test_lock_on_effect_param_with_short_form(self):
        self.ok("track k fx add filter cutoff=20000")
        self.ok("track k step 5 filter cutoff 100")
        self.assertEqual(self.track("k")["locks"], [{"step": 5, "param": "filter cutoff", "value": 100, "cond": ""}])

    def test_lock_value_is_clamped_to_the_range(self):
        self.ok("track k fx add filter")
        text = self.ok("track k step 5 filter cutoff 999999")
        self.assertIn("20000", text)
        self.assertEqual(self.track("k")["locks"][0]["value"], 20000)

    def test_relative_lock_value(self):
        self.ok("track k gain -6")
        self.ok("track k step 5 gain +=3")
        self.assertEqual(self.track("k")["locks"][0]["value"], -3)

    def test_lock_over_a_range(self):
        self.ok("track k step 1-8 pan 0.5")
        self.assertEqual([l["step"] for l in self.track("k")["locks"]], list(range(1, 9)))

    def test_locks_are_sorted_by_step(self):
        self.ok("track k step 9 gain -1 ; track k step 5 gain -2 ; track k step 1 gain -3")
        self.assertEqual([l["step"] for l in self.track("k")["locks"]], [1, 5, 9])

    def test_setting_a_lock_again_replaces_it(self):
        self.ok("track k step 5 gain -6 ; track k step 5 gain -9")
        locks = self.track("k")["locks"]
        self.assertEqual(len(locks), 1)
        self.assertEqual(locks[0]["value"], -9)

    def test_locks_of_different_params_coexist(self):
        self.ok("track k step 5 gain -6 ; track k step 5 pan 0.5")
        self.assertEqual(len(self.track("k")["locks"]), 2)

    def test_show_locks(self):
        self.ok("track k step 5 gain -6 {20%}")
        text = self.ok("track k step 5")
        self.assertIn("lock gain -6 {20%}", text)
        self.assertIn("step 1.2.1 lock gain -6 {20%}", self.ok("status"))

    def test_remove_a_lock(self):
        self.ok("track k step 5 gain -6 ; track k step 5 pan 0.5")
        self.assertEqual(self.ok("track k step 5 gain off"), "k step 1.2.1 gain lock removed\n")
        self.assertEqual([l["param"] for l in self.track("k")["locks"]], ["pan"])
        self.assertIn("no lock on gain", self.err("track k step 5 gain off"))

    def test_clear_locks(self):
        self.ok("track k step 1-8 gain -6")
        self.ok("track k step 9 pan 1")
        self.assertEqual(self.ok("track k step 1-8 clear"), "k step 1.1.1-1.2.4 locks cleared\n")
        self.assertEqual([l["param"] for l in self.track("k")["locks"]], ["pan"])

    def test_a_lock_removed_it_is_back_to_normal(self):
        self.ok("track k step 5 gain -12")
        self.ok("track k step 5 gain off")
        self.assertAlmostEqual(self.level(self.render()[0], 4), 0.4, places=3)

    def test_bad_locks(self):
        self.assertIn("missing value", self.err("track k step 5 gain"))
        self.assertIn("bad condition", self.err("track k step 5 gain -6 {0}"))
        self.err("track k step 5 nosuch 3")
        self.err("track k step 5 filter cutoff 100")  # no such effect on this track
        self.assertEqual(self.track("k")["locks"], [])

    def test_locks_follow_their_effect(self):
        self.ok("track k fx add filter ; track k step 5 filter cutoff 100")
        self.ok("track k fx rm filter")
        self.assertEqual(self.track("k")["locks"], [])  # removed along with the effect

    def test_locks_go_with_the_track(self):
        self.ok("track k step 5 gain -6")
        self.ok("track rm k ; track add k long.wav X")
        self.assertEqual(self.track("k")["locks"], [])

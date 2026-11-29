"""Patterns: what plays when - velocities, repeats, conditions, nudge, choke, free tracks, notes.

All timing is checked in renders at 120 bpm (a 16th = 6000 frames); a hit of the 0.5 click at
velocity v sounds at 0.5 * v.
"""
import os

from tbtest import TbTest, SR, step_frames, write_wav

STEP = step_frames()
VEL_X, VEL_ACCENT, VEL_GHOST = 0.75, 1.0, 0.4


class PatternText(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav")

    def test_show_and_set(self):
        self.assertEqual(self.ok("track k pattern"), "k pattern (empty)\n")
        self.assertEqual(self.ok("track k pattern x..x"), "k pattern 4 steps\n")
        self.assertEqual(self.ok("track k pattern"), "k pattern x..x\n")
        self.assertEqual(self.track("k")["pattern"], "x..x")

    def test_showing_is_not_an_edit(self):
        self.ok("track k pattern x...")
        self.ok("track k pattern")
        self.ok("undo")  # undoes the set, not the show
        self.assertEqual(self.track("k")["pattern"], "")

    def test_words_are_joined_and_layout_is_ignored(self):
        self.ok("track k pattern x... | x... X...")
        self.assertEqual(self.track("k")["pattern"].replace(" ", "").replace("|", ""), "x...x...X...")
        w, _ = self.render()
        self.assertOnsets(w, [0, 4, 8, 12])

    def test_short_forms(self):
        self.ok("t k p x.x.")
        self.assertEqual(self.track("k")["pattern"], "x.x.")
        self.ok("loop 2")
        self.ok("t k b 2 xxxx")
        self.assertEqual(self.track("k")["pattern"].replace(" ", ""), "x.x.x.x.x.x.x.x." + "xxxx" * 4)

    def test_bad_pattern_changes_nothing(self):
        self.ok("track k pattern x.x.")
        text = self.err("track k pattern x.z.")
        self.assertIn("bad pattern char 'z'", text)
        self.assertEqual(self.track("k")["pattern"], "x.x.")

    def test_bad_modifiers(self):
        for bad in ["x[0]", "x[129]", "x{0}", "x{0%}", "x{101%}", "x~51", "x:h3", "x(0)", "x[4"]:
            self.err(f"track k pattern {bad}")
        self.assertEqual(self.track("k")["pattern"], "")

    def test_too_long(self):
        self.ok("track k pattern " + "x" * 1024)
        self.assertIn("too long", self.err("track k pattern " + "x" * 1025))


class PatternSound(TbTest):
    def setUp(self):
        super().setUp()
        self.click()

    def hits(self, pattern, bars=None, **kw):
        self.ok(f"track add k click.wav {pattern}")
        w, _ = self.render(bars)
        return w

    def test_hits_are_at_their_steps(self):
        w = self.hits("x..x..x...x.....")
        self.assertOnsets(w, [0, 3, 6, 10])

    def test_a_short_pattern_repeats_on_its_own_length(self):
        self.assertOnsets(self.hits("x..."), [0, 4, 8, 12])

    def test_three_step_pattern(self):
        self.assertOnsets(self.hits("x.."), [0, 3, 6, 9, 12, 15])

    def test_pattern_spanning_the_loop(self):
        self.ok("loop 2")
        w = self.hits("x" + "." * 15 + ".x" + "." * 14)
        self.assertOnsets(w, [0, 17])

    def test_render_covers_the_whole_loop(self):
        self.ok("loop 4")
        w = self.hits("x" + "." * 63)
        self.assertEqual(w.n, 4 * 16 * STEP)
        self.assertOnsets(w, [0])

    def test_velocities(self):
        # . rest, x hit, X accent, o ghost, _ silent, 1-9
        w = self.hits("xXo1.5.9_.......")
        on = w.onsets()
        self.assertEqual(len(on), 6)
        levels = [w.mean(i + 100, i + 300) for i in on]
        want = [0.5 * v for v in (VEL_X, VEL_ACCENT, VEL_GHOST, 1 / 9, 5 / 9, 1)]
        for got, exp in zip(levels, want):
            self.assertAlmostEqual(got, exp, places=3)
        self.assertGreater(levels[1], levels[0])  # X louder than x
        self.assertGreater(levels[0], levels[2])  # x louder than o

    def test_rest_characters(self):
        self.assertOnsets(self.hits("x-_.x..........."), [0, 4])

    def test_x_repeat_hits_within_the_step(self):
        w = self.hits("x[4]" + "." * 15)
        self.assertOnsets(w, [0, 0.25, 0.5, 0.75])

    def test_x_repeat_count(self):
        self.ok("track add k click.wav ....x[3]...........")
        self.assertOnsets(self.render()[0], [4, 4 + 1 / 3, 4 + 2 / 3], tol=4)

    def test_repeat_of_64ths(self):
        self.ok("track add k click.wav x[4]" + "." * 15)
        w = self.render()[0]
        on = w.onsets()
        self.assertEqual([round((b - a) / (STEP / 4)) for a, b in zip(on, on[1:])], [1, 1, 1])

    def test_condition_every_nth_time(self):
        # x{4}: plays on every 4th pass of the step; pattern of 4 steps, 4 bars loop -> 16 passes
        self.ok("loop 4")
        w = self.hits("x{4}...")
        self.assertOnsets(w, [12, 28, 44, 60])

    def test_condition_every_second_time(self):
        self.ok("loop 2")
        w = self.hits("x{2}...")
        self.assertOnsets(w, [4, 12, 20, 28])

    def test_condition_results_are_the_same_in_every_render(self):
        self.ok("loop 4")
        self.ok("track add k click.wav x{4}...")
        a = self.render()[0].onsets()
        b = self.render(name="again.wav")[0].onsets()
        self.assertEqual(a, b)  # the same every render

    def test_probability_is_roughly_right_and_repeatable(self):
        self.ok("loop 16")
        self.ok("track add k click.wav " + "x{50%}" * 16)
        w1, _ = self.render()
        n = len(w1.onsets())
        self.assertGreater(n, 256 * 0.3)
        self.assertLess(n, 256 * 0.7)
        w2, _ = self.render(name="again.wav")
        self.assertEqual(w1.onsets(), w2.onsets())  # the same dice after every rewind

    def test_probability_edges(self):
        self.ok("track add k click.wav x{100%}x{100%}x{100%}x{100%}")
        self.assertEqual(len(self.render()[0].onsets()), 16)

    def test_probability_low(self):
        self.ok("loop 16")
        self.ok("track add k click.wav " + "x{5%}" * 16)
        n = len(self.render()[0].onsets())
        self.assertGreater(n, 2)
        self.assertLess(n, 256 * 0.15)

    def test_repeat_with_its_own_condition(self):
        # x[4]{2}: the step plays always, its repeats only on every 2nd pass
        self.ok("loop 2")
        self.ok("track add k click.wav x[4]{2}" + "." * 31)
        w = self.render()[0]
        # pass 1: just the hit; pass 2 does not come (pattern is 32 long, loop 2 bars): only 1 pass
        self.assertOnsets(w, [0])

    def test_repeat_with_its_own_condition_second_pass(self):
        self.ok("loop 2")
        self.ok("track add k click.wav x[4]{2}...............")
        w = self.render()[0]
        self.assertOnsets(w, [0, 16, 16.25, 16.5, 16.75])

    def test_nudge_list_shifts_steps(self):
        # shuffle: every 2nd 16th 25% of a 16th late
        self.ok("track add k click.wav xxxxxxxx........")
        self.assertEqual(self.ok("track k nudge 0 25"), "k nudge 0 25\n")
        self.assertOnsets(self.render()[0], [0, 1.25, 2, 3.25, 4, 5.25, 6, 7.25])

    def test_nudge_early(self):
        self.ok("track add k click.wav .x..x...")
        self.ok("track k nudge -25")
        self.assertOnsets(self.render()[0], [0.75, 3.75, 8.75, 11.75])

    def test_nudge_off(self):
        self.ok("track add k click.wav x.x.")
        self.ok("track k nudge 0 25")
        self.assertEqual(self.ok("track k nudge"), "k nudge off\n")
        self.assertEqual(self.track("k")["nudge"], [])
        self.assertOnsets(self.render()[0], [0, 2, 4, 6, 8, 10, 12, 14])

    def test_nudge_limits(self):
        self.ok("track add k click.wav x...")
        self.ok("track k nudge 10")
        self.assertIn("out of range", self.err("track k nudge 51"))
        self.err("track k nudge -51")
        self.err("track k nudge 10 x")
        self.assertEqual(self.track("k")["nudge"], [10])

    def test_step_nudge_in_the_pattern(self):
        self.ok("track add k click.wav x.x~30.x~-20x" + "." * 10)
        self.assertOnsets(self.render()[0], [0, 2.3, 3.8, 5])

    def test_step_nudge_adds_to_the_nudge_list(self):
        self.ok("track add k click.wav ..x~10............")
        self.ok("track k nudge 0 0 20")
        self.assertOnsets(self.render()[0], [2.3], tol=4)

    def level(self, w, step):
        return w.mean(step * STEP + 100, step * STEP + 300)

    def test_the_ghost_lock_starts_at_velocity_40_percent(self):
        self.ok("track add k click.wav xo..............")
        self.assertEqual(self.track("k")["ghost"], {"vel": -35, "locks": []})
        self.assertEqual(self.ok("track k ghost"), "k ghost  vel -35\n")

    def test_ghost_vel_is_relative_to_a_hit(self):
        self.ok("track add k click.wav xo..............")
        self.assertEqual(self.ok("track k ghost vel -10"), "k ghost vel -10\n")
        w = self.render()[0]
        self.assertAlmostEqual(self.level(w, 1), 0.5 * 0.65, places=3)
        self.ok("track k ghost vel 50")  # clamped to the full velocity
        self.assertAlmostEqual(self.level(self.render()[0], 1), 0.5, places=3)

    def test_a_ghost_offsets_params_and_the_next_hit_is_back_to_normal(self):
        self.ok("track add k click.wav xox.............")
        self.ok("track k ghost gain -6 ; track k ghost vel 0")
        w = self.render()[0]
        self.assertAlmostEqual(self.level(w, 1), self.level(w, 0) * 10 ** (-6 / 20), delta=0.005)
        self.assertAlmostEqual(self.level(w, 2), self.level(w, 0), delta=0.001)

    def test_the_ghost_offset_comes_on_top_of_a_step_lock(self):
        self.ok("track add k click.wav xo..............")
        self.ok("track k ghost gain -6 ; track k ghost vel 0 ; track k step 2 gain -12")
        w = self.render()[0]
        self.assertAlmostEqual(self.level(w, 1) / self.level(w, 0), 10 ** (-18 / 20), delta=0.005)

    def test_a_ghost_lock_on_an_effect_param(self):
        self.ok("track add k click.wav xo.x............ ; track k fx add gain ; track k ghost gain -6")
        self.assertEqual(self.track("k")["ghost"]["locks"], [{"param": "gain", "offset": -6}])

    def test_ghost_commands(self):
        self.ok("track add k click.wav xo..............")
        self.assertEqual(self.ok("track k ghost pan 0.5"), "k ghost pan 0.5\n")
        self.assertEqual(self.ok("track k ghost pan 0.25"), "k ghost pan 0.25\n")  # again = change
        self.assertEqual(self.track("k")["ghost"]["locks"], [{"param": "pan", "offset": 0.25}])
        self.assertIn("pan 0.25", self.ok("status"))
        self.assertEqual(self.ok("track k ghost pan off"), "k ghost pan removed\n")
        self.assertIn("no ghost lock", self.err("track k ghost pan off"))
        self.ok("track k ghost pan 0.1 ; track k ghost vel -5 ; track k ghost clear")
        self.assertEqual(self.track("k")["ghost"], {"vel": -35, "locks": []})

    def test_ghost_errors(self):
        self.ok("track add k click.wav xo.............. ; track add b click.wav")
        self.assertIn("missing offset", self.err("track k ghost pan"))
        self.assertIn("missing offset for vel", self.err("track k ghost vel"))
        self.assertIn("next after", self.err("track k ghost nope 1"))

    def test_ghost_locks_follow_the_track_and_undo(self):
        self.ok("track add k click.wav xo.............. ; track k ghost gain -6")
        self.ok("track k rename kick")
        self.assertEqual(self.track("kick")["ghost"]["locks"][0]["param"], "gain")
        self.ok("undo")
        self.assertEqual(self.track("k")["ghost"]["locks"][0]["param"], "gain")
        self.ok("track k ghost clear")
        self.ok("undo")
        self.assertEqual(len(self.track("k")["ghost"]["locks"]), 1)

    def test_ghost_locks_are_saved(self):
        self.ok("track add k click.wav xo.............. ; track k fx add gain ; track k ghost gain -6 ; track k ghost vel -20")
        before = self.track("k")["ghost"]
        self.ok("save g.tb ; track k ghost clear ; load g.tb")
        self.assertEqual(self.track("k")["ghost"], before)

    def test_a_silent_step_makes_no_sound_but_cuts_the_choke_group(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        self.ok("track add open long.wav x.._............ ; track open choke 1")
        w = self.render()[0]
        self.assertGreater(w.mean(2 * STEP, 2 * STEP + 1000), 0.25)  # still sounding before the silent step
        self.assertEqual(w.mean(3 * STEP + 1000, 3 * STEP + 4000), 0)  # cut by it (2 ms fade)
        self.assertEqual(len(w.onsets()), 1)

    def test_a_silent_step_without_a_choke_leaves_the_sample_ringing(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        self.ok("track add open long.wav x.._............")
        self.assertGreater(self.render()[0].mean(4 * STEP, 4 * STEP + 1000), 0.25)

    def test_a_silent_step_applies_its_locks(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        self.ok("track add open long.wav x..._........... ; track open step 5 gain -20")
        w = self.render()[0]
        self.assertAlmostEqual(w.mean(3 * STEP, 3 * STEP + 1000), 0.4 * VEL_X, places=3)
        self.assertAlmostEqual(w.mean(5 * STEP, 5 * STEP + 1000), 0.4 * VEL_X * 0.1, places=3)  # the ringing sample, 20 dB down
        self.assertEqual(len(w.onsets()), 1)

    def test_a_silent_step_ends_the_notes_of_a_synth_track(self):
        self.ok("track add s synth poly x:c4(8)................")
        held = self.render()[0].level(5 * STEP, 7 * STEP)
        self.assertGreater(held, 0.01)
        self.ok("track s pattern x:c4(8)_...............")
        self.assertLess(self.render()[0].level(5 * STEP, 7 * STEP), 0.3 * held)  # only the release tail is left

    def test_choke_cuts_the_group(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        write_wav(os.path.join(self.work, "tick.wav"), [0.0, 0.0] + [0.0] * 8)  # silent trigger
        self.ok("track add open long.wav x...............")
        self.ok("track add hat tick.wav ..x.............")
        # without a choke the long sample rings through the whole render
        w = self.render()[0]
        self.assertAlmostEqual(w.mean(3 * STEP, 3 * STEP + 1000), 0.4 * VEL_X, places=2)
        self.ok("track open choke 1 ; track hat choke 1")
        w = self.render()[0]
        self.assertGreater(w.mean(1 * STEP, 1 * STEP + 1000), 0.25)  # still sounding before the hat
        self.assertEqual(w.mean(2 * STEP + 1000, 2 * STEP + 4000), 0)  # cut by the hat's hit (2 ms fade)

    def test_choke_group_zero_is_off_and_groups_are_separate(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        self.ok("track add open long.wav x...............")
        self.ok("track add hat click.wav ..x.............")
        self.ok("track open choke 1 ; track hat choke 2")
        w = self.render()[0]
        self.assertGreater(w.mean(2 * STEP + 1000, 2 * STEP + 4000), 0.25)
        self.assertEqual(self.ok("track hat choke 0"), "hat choke off\n")

    def test_a_track_chokes_itself(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.4] * 40000)
        self.ok("track add open long.wav x.x.............")
        self.ok("track open choke 1")
        w = self.render()[0]
        # second hit cuts the first and starts again: still sounding, but only one voice (0.3, not 0.6)
        self.assertAlmostEqual(w.mean(2 * STEP + 1000, 2 * STEP + 4000), 0.4 * VEL_X, places=2)

    def test_choke_range(self):
        self.ok("track add k click.wav")
        self.err("track k choke -1")
        self.err("track k choke 100")
        self.ok("track k choke 99")
        self.assertEqual(self.track("k")["choke"], 99)

    FREE = [3 * i for i in range(22)]  # 4 bars, a hit every 3 steps all the way
    LOOPED = [3 * i for i in range(11)] + [32 + 3 * i for i in range(11)]  # restarts at every loop start (2 bars)

    def test_free_track_runs_on_its_own_length(self):
        self.ok("loop 2")
        self.ok("track add free f click.wav x..")
        self.assertOnsets(self.render(4)[0], self.FREE)

    def test_loop_track_restarts_with_the_loop(self):
        self.ok("loop 2")
        self.ok("track add f click.wav x..")
        self.assertOnsets(self.render(4)[0], self.LOOPED)

    def test_free_toggle(self):
        self.ok("loop 2")
        self.ok("track add f click.wav x..")
        self.assertEqual(self.ok("track f free"), "f is free\n")
        self.assertTrue(self.track("f")["free"])
        self.assertOnsets(self.render(4)[0], self.FREE)
        self.assertEqual(self.ok("track f free off"), "f follows the loop\n")
        self.assertFalse(self.track("f")["free"])
        self.assertOnsets(self.render(4)[0], self.LOOPED)
        self.ok("track f free on")
        self.assertTrue(self.track("f")["free"])

    def test_free_tracks_have_no_bars(self):
        self.ok("track add free f click.wav x..")
        self.assertIn("free track", self.err("track f bar 1 x"))

    def test_polyrhythm(self):
        self.ok("loop 3")
        self.ok("track add a click.wav x...")
        self.ok("track add free b click.wav x.....")
        # the loop has 48 steps: a hits every 4, b every 6 - together 12 + 8 hits, 4 coincide
        w = self.render()[0]
        self.assertEqual(len(w.onsets()), 12 + 8 - 4)


class Notes(TbTest):
    """x:c5 plays a sample at a pitch relative to the track's root note (c4 by default)."""

    def setUp(self):
        super().setUp()
        write_wav(os.path.join(self.work, "long.wav"), [0.2] * 4000)

    def length(self, pattern, root=None):
        self.ok("track add s long.wav " + pattern)
        if root:
            self.ok(f"track s note {root}")
        return self.render()[0].active_frames()

    def test_root_note_plays_unchanged(self):
        self.assertAlmostEqual(self.length("x:c4" + "." * 15), 4000, delta=3)

    def test_octave_up_and_down(self):
        self.assertAlmostEqual(self.length("x:c5" + "." * 15), 2000, delta=3)
        self.ok("track rm s")
        self.assertAlmostEqual(self.length("x:c3" + "." * 15), 8000, delta=3)

    def test_fifth(self):
        self.assertAlmostEqual(self.length("x:g4" + "." * 15), 4000 / 2 ** (7 / 12), delta=3)

    def test_x_without_note_plays_the_root(self):
        self.assertAlmostEqual(self.length("x" + "." * 15, root="c3"), 4000, delta=3)

    def test_notes_are_relative_to_the_root(self):
        self.assertAlmostEqual(self.length("x:c4" + "." * 15, root="c3"), 2000, delta=3)

    def test_note_command(self):
        self.ok("track add s long.wav")
        self.assertEqual(self.ok("track s note eb3"), "s root note d#3\n")
        self.assertIn("note d#3", self.ok("status"))
        self.assertEqual(self.track("s")["root"], "d#3")
        self.assertIn("bad note", self.err("track s note h4"))
        self.err("track s note")

    def test_chord_plays_all_notes(self):
        self.ok("track add s long.wav x:c4,e4,g4" + "." * 13)
        self.assertEqual(self.render()[0].level(100, 300) > 0.2 * VEL_X * 2, True)  # three voices add up

    def test_pitch_and_note_add_up(self):
        self.ok("track add s long.wav x:c5" + "." * 15)
        self.ok("track s pitch 12")
        self.assertAlmostEqual(self.render()[0].active_frames(), 1000, delta=3)

"""Patterns and the song: several patterns, the arrangement, loop markers, jump, views.

A pattern is the steps of all tracks plus a length. Renders at 120 bpm (a 16th = 6000 frames, a bar = 96000).
"""
import time

from tbtest import TbTest, step_frames

STEP = step_frames()
BAR = 16


class Patterns(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav x...")

    def test_one_pattern_to_begin_with(self):
        s = self.status()
        self.assertEqual(s["view"], "pattern")
        self.assertEqual(s["patterns"], [{"name": "p1", "bars": 1}])
        self.assertEqual(self.ok("pattern"), "1 p1  1 bar  (current)\n")

    def test_add_switches_and_starts_empty(self):
        self.ok("pattern add fill")
        s = self.status()
        self.assertEqual([p["name"] for p in s["patterns"]], ["p1", "fill"])
        self.assertEqual(s["pattern"], 2)
        self.assertEqual(self.track("k")["pattern"], "")
        self.ok("switch p1")
        self.assertEqual(self.track("k")["pattern"], "x...")

    def test_p_abbreviates_pattern(self):
        self.ok("p add fill")
        self.assertEqual(self.status()["pattern"], 2)

    def test_default_names_do_not_clash(self):
        self.ok("pattern add")
        self.ok("pattern add")
        self.ok("pattern rm 2")
        self.ok("pattern add")
        names = [p["name"] for p in self.status()["patterns"]]
        self.assertEqual(len(set(names)), 3)

    def test_steps_belong_to_their_pattern(self):
        self.ok("pattern add b ; track k pattern .x..")
        self.ok("switch 1")
        self.assertEqual(self.track("k")["pattern"], "x...")
        self.ok("switch b")
        self.assertEqual(self.track("k")["pattern"], ".x..")
        w, _ = self.render()
        self.assertOnsets(w, [1, 5, 9, 13])  # the pattern view plays the current pattern

    def test_dup_copies_steps_locks_nudge_and_length(self):
        self.ok("loop 2 ; track k pattern x...x... ; track k nudge 0 10 ; track k step 1 gain -6")
        original = self.track("k")["pattern"]
        self.ok("pattern dup copy")
        t = self.track("k")
        self.assertEqual(t["pattern"], original)
        self.assertEqual(t["nudge"], [0, 10])
        self.assertEqual(len(t["locks"]), 1)
        self.assertEqual(self.status()["patterns"][1], {"name": "copy", "bars": 2})
        self.ok("track k pattern xxxx")  # editing the copy leaves the original alone
        self.ok("switch 1")
        self.assertEqual(self.track("k")["pattern"], original)

    def test_new_tracks_exist_in_every_pattern(self):
        self.ok("pattern add b")
        self.click("c.wav")
        self.ok("track add c c.wav x...")
        self.ok("switch 1")
        self.assertEqual(self.track("c")["pattern"], "")
        self.ok("switch b")
        self.assertEqual(self.track("c")["pattern"], "x...")

    def test_loop_length_is_per_pattern(self):
        self.ok("loop 3 ; pattern add b ; loop 2")
        self.assertEqual([p["bars"] for p in self.status()["patterns"]], [3, 2])

    def test_rename_and_rm(self):
        self.ok("pattern add b")
        self.ok("pattern rename b verse")
        self.assertEqual([p["name"] for p in self.status()["patterns"]], ["p1", "verse"])
        self.ok("pattern rm verse")
        s = self.status()
        self.assertEqual([p["name"] for p in s["patterns"]], ["p1"])
        self.assertEqual(s["pattern"], 1)
        self.assertEqual(self.track("k")["pattern"], "x...")

    def test_errors(self):
        self.err("pattern rm 1")  # the last one stays
        self.err("switch nope")
        self.err("switch 2")
        self.err("pattern add 5")  # purely numeric names would clash with numbers
        self.err("pattern add p1")
        self.ok("pattern add b")
        self.err("pattern rename b p1")

    def test_errors_list_the_patterns(self):
        self.ok("pattern add chorus")
        self.assertIn("chorus", self.err("switch nope"))
        self.assertIn("pattern 2", self.err("switch nope"))

    def test_pattern_changes_undo_as_one_step(self):
        self.ok("pattern add b ; track k pattern xxxx")
        self.ok("undo")
        self.assertEqual([p["name"] for p in self.status()["patterns"]], ["p1"])
        self.assertEqual(self.track("k")["pattern"], "x...")

    def test_switching_is_not_undone(self):
        self.ok("pattern add b ; track k pattern .x..")
        self.ok("switch 1")
        self.ok("track k pattern xx..")
        self.ok("undo")
        self.assertEqual(self.status()["pattern"], 1)
        self.assertEqual(self.track("k")["pattern"], "x...")


class Song(TbTest):
    def position(self):
        time.sleep(0.15)
        return self.status()["position"]

    def setUp(self):
        super().setUp()
        self.click()
        # p1: a hit on step 0; p2: on step 8
        self.ok("track add k click.wav x...............")
        self.ok("pattern add p2 ; track k pattern ........x.......")
        self.ok("switch p1")

    def hits(self, w, bars):
        """Onsets as steps."""
        return [round(o / STEP) for o in w.onsets()]

    def test_arrangement_plays_by_bar(self):
        self.ok("song set p1 1 ; song set p2 2 ; song set p1 4")
        self.ok("view song")
        w, _ = self.render(4)  # the default loop is bars 1-4
        self.assertEqual(self.hits(w, 4), [0, 16 + 8, 48])

    def test_song_shows_the_arrangement(self):
        self.ok("song set p1 1 2 ; song set p2 4")
        self.assertIn("1-2 p1, 4 p2", self.ok("song"))
        self.assertEqual(self.status()["song"], [1, 1, 0, 2])

    def test_set_replaces_and_rm_empties(self):
        self.ok("song set p1 1 4")
        self.ok("song set p2 2 3")
        self.assertEqual(self.status()["song"], [1, 2, 2, 1])
        self.ok("song rm 2")
        self.assertEqual(self.status()["song"], [1, 0, 2, 1])
        self.ok("song rm 1 4")
        self.assertEqual(self.status()["song"], [])

    def test_song_errors(self):
        self.err("song set nope 1")
        self.err("song set p1 0")
        self.err("song set p1 257")
        self.err("song set p1 4 2")
        self.assertIn("p2", self.err("song set nope 1"))

    def test_a_run_starts_the_pattern_at_its_first_bar(self):
        # p3 is two bars long: a hit at step 0 and one at step 4 of its second bar
        self.ok("pattern add p3 ; loop 2 ; track k pattern x............... ....x...........")
        self.ok("song set p3 2 5")  # two passes of the pattern, not aligned to the song's bar grid
        self.ok("loop 1 5 ; view song")
        w, _ = self.render(5)
        self.assertEqual(self.hits(w, 5), [16, 32 + 4, 48, 64 + 4])

    def test_empty_bars_are_silent(self):
        self.ok("song set p1 1 ; song set p1 3")
        self.ok("view song")
        w, _ = self.render(4)
        self.assertEqual(self.hits(w, 4), [0, 32])

    def test_loop_markers_select_the_bars(self):
        self.ok("song set p1 1 ; song set p2 2 ; song set p1 3")
        self.ok("view song ; loop 2 3")
        w, text = self.render()  # two bars: 2 and 3
        self.assertIn("2 bars", text)
        self.assertEqual(self.hits(w, 2), [8, 16])

    def test_the_loop_repeats(self):
        self.ok("song set p2 2 ; view song ; loop 2 3")
        w, _ = self.render(3)  # bars 2 3 2
        self.assertEqual(self.hits(w, 3), [8, 32 + 8])

    def test_the_same_bar_twice_switches_the_loop_off(self):
        self.ok("song set p1 1 ; song set p2 2 3 ; view song ; loop 2 2")
        s = self.status()
        self.assertFalse(s["song_loop_on"])
        self.assertEqual(s["song_loop"], [2, 2])  # the markers stay
        self.assertEqual(s["loop_bars"], 3)  # the whole song
        w, text = self.render(4)  # bars 1 2 3 and over again
        self.assertEqual(self.hits(w, 4), [0, 16 + 8, 32 + 8, 48])

    def test_without_a_loop_jump_reaches_the_whole_song(self):
        self.ok("song set p1 1 4 ; view song ; loop 2 2")
        self.ok("jump 4")
        self.assertAlmostEqual(self.position(), 48, delta=0.01)
        self.assertIn("bars 1..4", self.err("jump 5"))

    def test_loop_on_again_restores_the_markers(self):
        self.ok("view song ; loop 3 5 ; loop 2 2 ; loop 3 5")
        self.assertTrue(self.status()["song_loop_on"])

    def test_an_empty_song_without_a_loop_is_one_silent_bar(self):
        self.ok("view song ; loop 2 2")
        self.assertEqual(self.status()["loop_bars"], 1)

    def test_pattern_view_ignores_the_song(self):
        self.ok("song set p2 1 4")
        w, _ = self.render(2)
        self.assertEqual(self.hits(w, 2), [0, 16])  # p1 is the current pattern

    def test_tracks_follow_their_own_pattern_each_bar(self):
        self.click("c.wav", n=400, level=0.25)
        self.ok("track add c c.wav")  # silent in p1
        self.ok("switch p2 ; track c pattern x...............")
        self.ok("song set p1 1 ; song set p2 2 ; view song ; loop 1 2")
        w, _ = self.render(2)
        # bar 1: k at 0; bar 2: k at 8 and c at 0 (summed with level .5*.75 + .25*.75 only when together)
        self.assertEqual(self.hits(w, 2), [0, 16, 16 + 8])

    def test_removing_a_pattern_updates_the_song(self):
        self.ok("pattern add p3")
        self.ok("song set p1 1 ; song set p2 2 ; song set p3 3")
        self.ok("pattern rm p2")
        self.assertEqual(self.status()["song"], [1, 0, 2])

    def test_song_is_one_undo_step(self):
        self.ok("song set p1 1 ; song set p2 2")
        self.ok("undo")
        self.assertEqual(self.status()["song"], [])


class LoopAndJump(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav x...")

    def test_loop_means_the_pattern_length_in_the_pattern_view(self):
        self.ok("loop 3")
        s = self.status()
        self.assertEqual(s["patterns"][0]["bars"], 3)
        self.assertEqual(s["song_loop"], [1, 4])

    def test_loop_one_number_sets_markers_in_the_song_view(self):
        self.ok("view song ; loop 6")
        s = self.status()
        self.assertEqual(s["song_loop"], [1, 6])
        self.assertEqual(s["patterns"][0]["bars"], 1)
        self.assertEqual(s["loop_bars"], 6)

    def test_loop_two_numbers_are_markers_in_any_view(self):
        self.ok("loop 3 7")
        self.assertEqual(self.status()["song_loop"], [3, 7])
        self.ok("view song")
        self.ok("loop 2 5")
        self.assertEqual(self.status()["song_loop"], [2, 5])
        self.assertEqual(self.status()["patterns"][0]["bars"], 1)

    def test_bad_markers(self):
        for bad in ["loop 0 3", "loop 5 3", "loop 1 300"]:
            self.err(bad)
        self.assertEqual(self.status()["song_loop"], [1, 4])

    def test_views(self):
        self.assertEqual(self.ok("view").strip(), "view pattern")
        self.ok("view song")
        self.assertEqual(self.status()["view"], "song")
        self.ok("view pattern")
        self.assertEqual(self.status()["view"], "pattern")
        self.err("view nope")

    def test_view_is_not_undone(self):
        self.ok("tempo 100")
        self.ok("view song")
        self.ok("undo")
        self.assertEqual(self.status()["view"], "song")

    def position(self):
        time.sleep(0.15)
        return self.status()["position"]

    def test_jump_to_a_bar(self):
        self.ok("loop 4")
        self.ok("jump 3")
        self.assertAlmostEqual(self.position(), 32, delta=0.01)

    def test_jump_to_bar_beat_sixteenth(self):
        self.ok("loop 4")
        self.ok("jump 2.3.1")
        self.assertAlmostEqual(self.position(), 16 + 8, delta=0.01)

    def test_jump_to_a_time(self):
        self.ok("loop 8")  # 120 bpm: a bar is 2 s
        self.ok("jump 0:06")
        self.assertAlmostEqual(self.position(), 48, delta=0.01)
        self.ok("jump 10s")
        self.assertAlmostEqual(self.position(), 80, delta=0.01)

    def test_jump_follows_the_tempo(self):
        self.ok("loop 8 ; tempo 60")  # a bar is 4 s
        self.ok("jump 8s")
        self.assertAlmostEqual(self.position(), 32, delta=0.01)

    def test_jump_stays_inside_the_loop(self):
        self.assertIn("bars 1..1", self.err("jump 2"))
        self.ok("view song ; loop 3 5")
        self.err("jump 2")
        self.err("jump 6")
        self.ok("jump 4")
        self.assertAlmostEqual(self.position(), 48, delta=0.01)

    def test_bad_positions(self):
        for bad in ["jump", "jump x", "jump 0", "jump 1.5.1", "jump 1.1", "jump -3"]:
            self.err(bad)

    def test_jump_while_playing_continues_from_there(self):
        self.ok("loop 4 ; tempo 600 ; play")
        self.ok("jump 3")
        time.sleep(0.05)
        self.assertGreaterEqual(self.status()["position"], 32 - 0.01)
        self.ok("stop")

    def test_stop_returns_to_the_loop_start(self):
        self.ok("song set p1 1 8 ; view song ; loop 3 4")
        self.ok("play")
        time.sleep(0.05)
        self.ok("stop")
        self.assertAlmostEqual(self.position(), 32, delta=0.01)

    def test_jump_is_not_an_undo_step(self):
        self.ok("loop 4 ; tempo 100")
        self.ok("jump 3")
        self.ok("undo")
        self.assertEqual(self.status()["bpm"], 120)
        self.assertEqual(self.status()["patterns"][0]["bars"], 1)


class SaveLoad(TbTest):
    def test_patterns_and_song_survive_save_and_load(self):
        self.click()
        self.ok("track add k click.wav x...")
        self.ok("loop 2 ; track k pattern x...x... ; track k step 1 gain -6")
        first = self.track("k")["pattern"]
        self.ok("pattern add verse ; loop 3 ; track k pattern .x.. ; track k nudge 5 -5")
        self.ok("song set p1 1 2 ; song set verse 3 5 ; loop 2 5")
        self.ok("save probe.tb")
        before = self.status()
        self.ok("pattern add junk ; song rm 1 9")
        self.ok("load probe.tb")
        after = self.status()
        for key in ("patterns", "pattern", "song", "song_loop"):
            self.assertEqual(before[key], after[key], key)
        self.assertEqual(self.track("k")["pattern"], ".x..")
        self.assertEqual(self.track("k")["nudge"], [5, -5])
        self.ok("switch p1")
        t = self.track("k")
        self.assertEqual(t["pattern"], first)
        self.assertEqual(t["locks"][0]["param"], "gain")

    def test_loading_an_old_project_gives_one_pattern(self):
        self.click()
        self.project("old.tb", "tempo 100\nloop 2\ntrack add k click.wav\ntrack k pattern x...x...\n")
        self.ok("load old.tb")
        s = self.status()
        self.assertEqual(s["patterns"], [{"name": "p1", "bars": 2}])
        self.assertEqual(s["song"], [])

    def test_load_keeps_the_view_and_reads_loop_as_a_pattern_length(self):
        self.click()
        self.project("p.tb", "loop 3\ntrack add k click.wav x...\n")
        self.ok("view song")
        self.ok("load p.tb")
        s = self.status()
        self.assertEqual(s["view"], "song")
        self.assertEqual(s["patterns"][0]["bars"], 3)
        self.assertEqual(s["song_loop"], [1, 4])

    def test_status_text_names_the_view_and_pattern(self):
        text = self.ok("status")
        self.assertIn("pattern view", text)
        self.assertIn("pattern 1 p1", text)


class Help(TbTest):
    def test_new_commands_are_in_the_help(self):
        for word in ("jump", "switch", "view", "song set", "pattern add", "loop <from> <to>"):
            self.assertIn(word, self.ok("help"), word)

    def test_incomplete_commands_list_what_follows(self):
        self.ok("pattern add chorus")
        self.assertIn("chorus", self.err("switch"))
        self.assertIn("chorus", self.err("song set"))
        self.assertIn("song set", self.err("song nope"))

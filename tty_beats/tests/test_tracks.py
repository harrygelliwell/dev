"""Adding, addressing, naming and removing tracks; gain, pan, pitch, mute, solo."""
import os

from tbtest import TbTest, SR, step_frames, write_wav

STEP = step_frames()


class TrackManagement(TbTest):
    def setUp(self):
        super().setUp()
        self.click()

    def test_add(self):
        self.assertEqual(self.ok("track add kick click.wav"), "track 1 kick added\n")
        self.assertEqual(self.ok("track add snare click.wav"), "track 2 snare added\n")
        names = [t["name"] for t in self.status()["tracks"]]
        self.assertEqual(names, ["kick", "snare"])
        t = self.track("kick")
        self.assertEqual((t["kind"], t["gain_db"], t["pan"], t["pitch"], t["mute"], t["solo"], t["free"], t["choke"]),
                         ("sample", 0, 0, 0, False, False, False, 0))
        self.assertTrue(t["sample"].endswith("click.wav"))

    def test_add_with_pattern(self):
        self.ok("track add k click.wav x..x")
        self.assertEqual(self.track("k")["pattern"], "x..x")
        self.ok("track add j click.wav x.. x")  # words are joined
        self.assertEqual(self.track("j")["pattern"], "x..x")

    def test_add_without_sample_is_silent(self):
        self.ok("track add empty")
        self.assertIn("(no sample)", self.ok("status"))
        self.ok("track empty pattern x...")
        w, text = self.render()
        self.assertEqual(w.peak(), 0)
        self.assertIn("-inf", text)

    def test_add_free(self):
        self.assertEqual(self.ok("track add free f click.wav x.."), "free track 1 f added\n")
        self.assertTrue(self.track("f")["free"])
        self.assertIn("FREE", self.ok("status"))

    def test_sample_must_exist(self):
        self.assertIn("sample not found", self.err("track add k nothere.wav"))
        self.assertEqual(self.status()["tracks"], [])

    def test_samples_of_the_project_are_found_by_name(self):
        self.ok("track add k kick.wav")  # from samples/
        self.assertTrue(self.track("k")["sample"].endswith("kick.wav"))

    def test_samples_by_absolute_path(self):
        self.ok(f"track add k {self.work}/click.wav")  # a temporary file outside the project is fine
        self.assertEqual(self.track("k")["sample"], f"{self.work}/click.wav")

    def test_samples_below_samples_are_named_relative_to_it(self):
        self.ok("track add k kick.wav")
        self.assertEqual(self.track("k")["sample"], "kick.wav")
        self.ok(f"track add j {self.root}/samples/kick909.wav")  # also when given with the whole path
        self.assertEqual(self.track("j")["sample"], "kick909.wav")

    def test_samples_are_only_searched_in_samples(self):
        with open(os.path.join(self.root, "rootonly.wav"), "wb"):
            pass
        write_wav(os.path.join(self.root, "rootonly.wav"), [0.5] * 100)
        self.assertIn("sample not found", self.err("track add k rootonly.wav"))

    def test_a_sample_in_a_subfolder_or_behind_a_symlink_is_named_relative(self):
        samples = os.path.join(self.root, "samples")
        os.remove(samples)
        os.mkdir(samples)
        outside = os.path.join(self.tmp, "outside.wav")
        write_wav(outside, [0.5] * 100)
        os.symlink(outside, os.path.join(samples, "linked.wav"))
        os.mkdir(os.path.join(samples, "drums"))
        write_wav(os.path.join(samples, "drums", "tom.wav"), [0.5] * 100)
        self.ok("track add k linked ; track add j drums/tom")
        self.assertEqual(self.track("k")["sample"], "linked.wav")
        self.assertEqual(self.track("j")["sample"], "drums/tom.wav")
        self.ok("track k pattern x...")
        w, _ = self.render()
        self.assertGreater(w.peak(), 0.1)

    def test_the_extension_may_be_left_out_if_unambiguous(self):
        self.ok("track add k kick909")
        self.assertEqual(self.track("k")["sample"], "kick909.wav")
        self.ok("track k sample snare")
        self.assertEqual(self.track("k")["sample"], "snare.wav")

    def test_an_ambiguous_name_needs_its_extension(self):
        samples = os.path.join(self.root, "samples")
        os.remove(samples)  # a private samples/ with two files of the same name
        os.mkdir(samples)
        write_wav(os.path.join(samples, "a.wav"), [0.5] * 100)
        write_wav(os.path.join(samples, "a.aiff"), [0.5] * 100)
        text = self.err("track add k a")
        self.assertIn("ambiguous", text)
        self.assertIn("a.wav", text)
        self.assertIn("a.aiff", text)
        self.ok("track add k a.wav")

    def test_status_shows_samples_without_the_extension_when_unique(self):
        self.ok("track add k kick909")
        self.assertIn("kick909 ", self.ok("status"))
        self.assertNotIn("kick909.wav", self.ok("status"))

    def test_addressing_by_name_case_and_index(self):
        self.ok("track add kick click.wav ; track add snare click.wav")
        self.ok("track Kick gain -1")
        self.ok("track 2 gain -2")
        self.ok("track SNARE pan 0.5")
        self.assertEqual(self.track("kick")["gain_db"], -1)
        self.assertEqual((self.track("snare")["gain_db"], self.track("snare")["pan"]), (-2, 0.5))
        self.ok("t kick gain -3")  # t = track
        self.assertEqual(self.track("kick")["gain_db"], -3)

    def test_bad_track_references(self):
        self.ok("track add kick click.wav")
        self.assertIn("no track 'nope'", self.err("track nope gain 1"))
        self.assertIn("no track 0", self.err("track 0 gain 1"))
        self.assertIn("no track 2", self.err("track 2 gain 1"))

    def test_name_shortcut_without_track_keyword(self):
        self.ok("track add bass click.wav")
        self.ok("bass gain -4")
        self.ok("bass p x.x.")
        self.assertEqual(self.track("bass")["gain_db"], -4)
        self.assertEqual(self.track("bass")["pattern"], "x.x.")

    def test_remove(self):
        self.ok("track add a click.wav ; track add b click.wav ; track add c click.wav")
        self.assertEqual(self.ok("track rm b"), "track b removed\n")
        self.assertEqual([t["name"] for t in self.status()["tracks"]], ["a", "c"])
        self.ok("track rm 1")  # by index; indices shift
        self.assertEqual([t["name"] for t in self.status()["tracks"]], ["c"])
        self.err("track rm b")

    def test_names_are_unique_ignoring_case(self):
        self.ok("track add kick click.wav")
        self.assertIn("taken by a track", self.err("track add KICK click.wav"))
        self.assertEqual(len(self.status()["tracks"]), 1)

    def test_names_cannot_collide_with_lfos(self):
        self.ok("lfo add wobble")
        self.assertIn("taken by an lfo", self.err("track add wobble click.wav"))
        self.ok("track add kick click.wav")
        self.assertIn("taken by a track", self.err("lfo add kick"))

    def test_bad_names(self):
        for bad in ["play", "track", "free", "lfo", "123", "bad!", "a.b", "a/b", "synth", "midi", "t"]:
            self.assertIn("bad name", self.err(f"track add {bad} click.wav"), bad)
        for good in ["kick_2", "hi-hat", "Bass", "a1"]:
            self.ok(f"track add {good} click.wav")

    def test_rename(self):
        self.ok("track add kick click.wav ; track add snare click.wav")
        self.ok("track kick rename boom")
        self.assertEqual([t["name"] for t in self.status()["tracks"]], ["boom", "snare"])
        self.ok("boom gain -2")  # the new name works
        self.err("track kick gain -2")
        self.assertIn("taken", self.err("track boom rename snare"))
        self.ok("track boom rename BOOM")  # case only
        self.assertEqual(self.track("BOOM")["gain_db"], -2)
        self.err("track boom rename play")

    def test_rename_keeps_routes_and_locks(self):
        self.ok("track add kick click.wav x... ; lfo add w ; lfo w to kick gain 3 ; kick step 1 gain -6")
        self.ok("track kick rename boom")
        self.assertEqual(self.lfo("w")["routes"][0]["target"], "boom gain")
        self.assertEqual(self.track("boom")["locks"][0]["param"], "gain")

    def test_change_sample(self):
        self.ok("track add k click.wav")
        self.ok("track k sample snare.wav")
        self.assertTrue(self.track("k")["sample"].endswith("snare.wav"))
        self.err("track k sample nothere.wav")
        self.assertTrue(self.track("k")["sample"].endswith("snare.wav"))

    def test_sample_list(self):
        self.ok("track add k click.wav")
        text = self.ok("track k sample")
        self.assertIn("kick.wav", text)
        self.assertIn("snare.wav", text)
        self.assertEqual(text, self.ok("track k sample list"))
        self.ok("undo")  # listing is not an edit: this undoes the add
        self.assertEqual(self.status()["tracks"], [])

    def test_status_shows_every_track(self):
        self.ok("track add kick click.wav x... ; track add snare click.wav .x..")
        text = self.ok("status")
        self.assertIn("1 kick  click.wav", text)
        self.assertIn("2 snare  click.wav", text)
        self.assertIn("pattern x...", text)
        self.assertIn("pattern .x..", text)


class TrackSound(TbTest):
    """gain, pan, pitch, mute and solo, heard in a render (a click of 0.5 at velocity x = 0.75)."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav X...............")  # one hit per bar; X = full velocity: 0.5

    def level(self, w=None):
        w = w or self.render()[0]
        return w.mean(100, 300, "L"), w.mean(100, 300, "R")

    def test_unity(self):
        l, r = self.level()
        self.assertAlmostEqual(l, 0.5, places=3)
        self.assertAlmostEqual(r, 0.5, places=3)

    def test_gain(self):
        self.ok("track a gain -6")
        self.assertAlmostEqual(self.level()[0], 0.5 * 10 ** (-6 / 20), places=3)
        self.ok("track a gain +6")
        self.assertAlmostEqual(self.level()[0], 0.5 * 10 ** (6 / 20), places=3)

    def test_velocity_times_gain(self):
        self.ok("track a pattern x...")
        self.ok("track a gain -6")
        self.assertAlmostEqual(self.level()[0], 0.5 * 0.75 * 10 ** (-6 / 20), places=3)

    def test_hard_pan(self):
        self.ok("track a pan -1")
        l, r = self.level()
        self.assertAlmostEqual(l, 0.5, places=3)
        self.assertEqual(r, 0)
        self.ok("track a pan 1")
        l, r = self.level()
        self.assertEqual(l, 0)
        self.assertAlmostEqual(r, 0.5, places=3)

    def test_pan_between(self):
        self.ok("track a pan 0.5")
        l, r = self.level()
        self.assertGreater(r, l)
        self.assertGreater(l, 0)

    def test_center_is_equal_on_both_sides(self):
        l, r = self.level()
        self.assertAlmostEqual(l, r, places=6)

    def test_pitch_changes_playback_speed(self):
        write_wav(os.path.join(self.work, "long.wav"), [0.5] * 4000)
        self.ok("track a sample long.wav")
        base = self.render()[0].active_frames()
        self.assertAlmostEqual(base, 4000, delta=3)
        self.ok("track a pitch 12")
        self.assertAlmostEqual(self.render()[0].active_frames(), 2000, delta=3)
        self.ok("track a pitch -12")
        self.assertAlmostEqual(self.render()[0].active_frames(), 8000, delta=3)

    def test_mute(self):
        self.ok("track a mute")
        self.assertIn("MUTE", self.ok("status"))
        self.assertTrue(self.track("a")["mute"])
        self.assertEqual(self.render()[0].peak(), 0)
        self.ok("track a unmute")
        self.assertFalse(self.track("a")["mute"])
        self.assertGreater(self.render()[0].peak(), 0.4)

    def test_solo(self):
        write_wav(os.path.join(self.work, "click2.wav"), [0.25] * 400)
        self.ok("track add b click2.wav ....X...........")
        self.ok("track b solo")
        self.assertIn("SOLO", self.ok("status"))
        w = self.render()[0]
        self.assertEqual(len(w.onsets()), 1)  # only b
        self.assertAlmostEqual(w.onsets()[0], 4 * STEP, delta=3)
        self.ok("track a solo")  # both solo: both heard
        self.assertEqual(len(self.render()[0].onsets()), 2)
        self.ok("track a unsolo ; track b unsolo")
        self.assertEqual(len(self.render()[0].onsets()), 2)

    def test_mute_beats_solo(self):
        self.ok("track a solo ; track a mute")
        self.assertEqual(self.render()[0].peak(), 0)

    def test_solo_silences_all_the_others_even_without_solo_on_them(self):
        self.ok("track add b click.wav ....X...........")
        self.ok("track a solo")
        w = self.render()[0]
        self.assertEqual(len(w.onsets()), 1)
        self.assertAlmostEqual(w.onsets()[0], 0, delta=3)

    def test_master_gain(self):
        self.ok("master gain -6")
        self.assertAlmostEqual(self.level()[0], 0.5 * 10 ** (-6 / 20), places=3)

    def test_track_gain_and_master_gain_add(self):
        self.ok("track a gain -6 ; master gain -6")
        self.assertAlmostEqual(self.level()[0], 0.5 * 0.25, delta=0.002)

    def test_tracks_are_summed(self):
        write_wav(os.path.join(self.work, "click2.wav"), [0.25] * 400)
        self.ok("track add b click2.wav X...............")
        self.assertAlmostEqual(self.render()[0].mean(100, 300), 0.75, delta=0.001)

"""Automation: curves over the song's bars. Renders at 120 bpm (a 16th = 6000 frames, a bar = 96000)."""
from tbtest import TbTest, step_frames, db

STEP = int(step_frames())
BAR = 16 * STEP


class AutoCommands(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav x... ; song set p1 1 4")

    def auto(self, target="k gain"):
        return next(a for a in self.status()["autos"] if a["target"] == target)

    def test_none_to_begin_with(self):
        self.assertEqual(self.status()["autos"], [])
        self.assertEqual(self.ok("auto"), "no automations\n")

    def test_set_creates_and_keeps_the_points_sorted(self):
        self.assertEqual(self.ok("auto k gain set 3 -12"), "auto k gain bar 3 = -12\n")
        self.ok("auto k gain set 1 0 ; auto k gain set 2.5 -6")
        self.assertEqual(self.auto(), {"target": "k gain", "shape": "linear", "points": [
            {"bar": 1, "value": 0}, {"bar": 2.5, "value": -6}, {"bar": 3, "value": -12}]})

    def test_to_moves_the_curve_to_another_target_and_cuts_it_to_the_range(self):
        self.ok("auto k gain set 1 -6 ; auto k gain set 3 20 ; auto k gain shape step ; auto k pan set 2 0.5")
        self.ok("auto k gain to k pitch")  # pitch: -48..48
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k pitch", "k pan"])
        self.assertEqual(self.auto("k pitch"), {"target": "k pitch", "shape": "step", "points": [{"bar": 1, "value": -6}, {"bar": 3, "value": 20}]})
        self.assertIn("already an automation", self.err("auto k pitch to k pan"))
        self.assertIn("no automation", self.err("auto k gain to k pitch"))
        self.ok("auto k pitch to k gain ; auto k gain to k pitch")
        self.assertEqual(self.auto("k pitch")["points"], [{"bar": 1, "value": -6}, {"bar": 3, "value": 20}])

    def test_copy_puts_the_same_curve_on_another_target_and_keeps_the_first(self):
        self.ok("auto k gain set 1 -6 ; auto k gain set 3 20 ; auto k gain shape step")
        self.ok("auto k gain copy k pitch")  # pitch: -48..48
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k gain", "k pitch"])
        self.assertEqual(self.auto("k pitch"), {"target": "k pitch", "shape": "step", "points": [{"bar": 1, "value": -6}, {"bar": 3, "value": 20}]})
        self.assertEqual(len(self.auto("k gain")["points"]), 2)
        self.assertIn("already an automation", self.err("auto k gain copy k pitch"))
        self.assertIn("no automation", self.err("auto k pan copy k pitch"))

    def test_mute_and_solo_can_be_automated_but_not_locked(self):
        self.ok("track add h click.wav x... ; auto k mute set 1 0 ; auto k mute set 2 1 ; auto h solo set 3 1")
        self.assertEqual(self.auto("k mute")["shape"], "step")  # on/off jumps
        self.assertIn("mute", self.err("track k step 1 mute 1"))
        self.assertIn("mute", self.err("lfo add w sine 1/4 ; lfo w to k mute 1"))
        self.assertIn("mute", self.err("auto k"))  # the hint lists them

    def test_the_same_bar_changes_the_point(self):
        self.ok("auto k gain set 2 -6 ; auto k gain set 2 -9")
        self.assertEqual(self.auto()["points"], [{"bar": 2, "value": -9}])

    def test_list_and_show(self):
        self.ok("auto k gain set 1 0 ; auto k pan set 2.5 0.5")
        self.assertEqual(self.ok("auto"), "auto k gain  linear  1:0\nauto k pan  linear  2.5:0.5\n")
        self.assertEqual(self.ok("auto k pan"), "auto k pan  linear  2.5:0.5\n")
        self.assertIn("auto k pan", self.ok("status"))

    def test_add_makes_an_empty_one_once(self):
        self.assertEqual(self.ok("auto k gain add"), "auto k gain added\n")
        self.assertEqual(self.auto()["points"], [])
        self.assertIn("already", self.err("auto k gain add"))

    def test_rm_clear_and_shape(self):
        self.ok("auto k gain set 1 0 ; auto k gain set 2 -6")
        self.assertEqual(self.ok("auto k gain rm 2"), "auto k gain point at 2 removed\n")
        self.assertIn("no point at bar 2", self.err("auto k gain rm 2"))
        self.assertEqual(self.ok("auto k gain shape step"), "auto k gain step\n")
        self.assertEqual(self.auto()["shape"], "step")
        self.assertIn("linear|step", self.err("auto k gain shape curvy"))
        self.assertEqual(self.ok("auto k gain clear"), "auto k gain cleared\n")
        self.assertEqual(self.status()["autos"], [])
        self.assertIn("no automation", self.err("auto k gain clear"))
        self.assertIn("no automation", self.err("auto k gain rm 1"))

    def test_values_are_clamped_to_the_range(self):
        self.ok("auto k pan set 1 5 ; auto k gain set 1 -200")
        self.assertEqual(self.auto("k pan")["points"][0]["value"], 1)
        self.assertEqual(self.auto("k gain")["points"][0]["value"], -96)

    def test_relative_values(self):
        self.ok("k gain -6")
        self.ok("auto k gain set 1 -=3")
        self.assertEqual(self.auto()["points"][0]["value"], -9)

    def test_bad_bars(self):
        for bad in ["0", "0.5", "258", "x", "1.2.3"]:
            self.assertIn("bad bar", self.err(f"auto k gain set {bad} 0"), bad)
        self.assertEqual(self.status()["autos"], [])

    def test_missing_arguments_say_what_is_missing(self):
        self.assertIn("missing <bar> <value>", self.err("auto k gain set"))
        self.assertIn("missing <bar>", self.err("auto k gain rm"))
        self.assertIn("missing linear|step", self.err("auto k gain shape"))

    def test_targets(self):
        self.ok("track k fx add filter")
        self.ok("auto k filter cutoff set 1 800 ; auto master gain set 1 -3 ; auto k pitch set 1 2")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k filter cutoff", "master gain", "k pitch"])
        self.assertEqual(self.auto("master gain")["points"][0]["value"], -3)

    def test_master_effects(self):
        self.ok("master fx add filter ; auto master filter cutoff set 1 900")
        self.assertEqual(self.auto("master filter cutoff")["points"][0]["value"], 900)

    def test_a_bad_target_lists_the_possibilities(self):
        self.assertIn("targets:", self.err("auto nope gain set 1 0"))
        self.ok("track k fx add filter")
        self.assertIn("incomplete target", self.err("auto k filter set 1 0"))

    def test_lfo_params_cannot_be_automated(self):
        self.ok("lfo add w")
        self.assertIn("LFO params", self.err("auto w depth set 1 0.5"))

    def test_removing_the_target_removes_the_automation(self):
        self.ok("track add b click.wav ; auto k gain set 1 0 ; auto b gain set 1 0")
        self.ok("track rm k")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["b gain"])

    def test_one_undo_step(self):
        self.ok("auto k gain set 1 0 ; auto k gain set 2 -6")
        self.ok("undo")
        self.assertEqual(self.status()["autos"], [])
        self.ok("redo")
        self.assertEqual(len(self.auto()["points"]), 2)

    def test_hint_lists_the_targets(self):
        text = self.err("auto k")
        self.assertIn("gain", text)

    def test_save_and_load(self):
        self.ok("track k fx add filter")
        self.ok("auto k filter cutoff set 1 800 ; auto k filter cutoff set 2.25 300 ; auto k filter cutoff shape step ; auto k pan add")
        before = self.status()["autos"]
        self.ok("save a.tb ; auto k filter cutoff clear ; auto k pan clear ; load a.tb")
        self.assertEqual(self.status()["autos"], before)


class AutoSound(TbTest):
    """A constant block on every 16th: the level of a bar shows the gain automation."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav xxxxxxxxxxxxxxxx ; song set p1 1 4 ; loop 1 4 ; view song")
        w, _ = self.render(1)
        self.ref = w.level(STEP + 100, STEP + 400)  # a hit at 0 dB; the first 64 frames of a hit may glide to a new gain

    def gain_db(self, w, bar, step):
        """The level of a hit in dB, 0 = unautomated."""
        return db(w.level((bar * 16 + step) * STEP + 100, (bar * 16 + step) * STEP + 400) / self.ref)

    def test_automated_mute_silences_the_bars_in_between(self):
        self.ok("auto k mute set 1 0 ; auto k mute set 2 1 ; auto k mute set 3 0")
        w, _ = self.render(4)
        self.assertGreater(w.level(STEP + 100, STEP + 400), 0.5 * self.ref)
        self.assertLess(w.level(BAR + STEP + 100, BAR + STEP + 400), 0.01 * self.ref)
        self.assertGreater(w.level(2 * BAR + STEP + 100, 2 * BAR + STEP + 400), 0.5 * self.ref)

    def test_automated_solo_mutes_the_other_tracks(self):
        self.ok("track add h click.wav xxxxxxxxxxxxxxxx ; auto h solo set 1 0 ; auto h solo set 2 1")
        w, _ = self.render(3)
        self.assertGreater(w.level(STEP + 100, STEP + 400), 1.5 * self.ref)  # both tracks
        self.assertLess(w.level(BAR + STEP + 100, BAR + STEP + 400), 1.5 * self.ref)  # h alone

    def test_a_ramp_goes_between_the_points(self):
        self.ok("auto k gain set 1 0 ; auto k gain set 3 -12")
        w, _ = self.render(4)
        self.assertAlmostEqual(self.gain_db(w, 0, 1), -12 / 32, delta=0.2)
        self.assertAlmostEqual(self.gain_db(w, 1, 0), -6, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 1, 8), -9, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 2, 0), -12, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 3, 0), -12, delta=0.6)  # held after the last point

    def test_the_first_value_is_held_before_it(self):
        self.ok("auto k gain set 3 -12")
        w, _ = self.render(4)
        self.assertAlmostEqual(self.gain_db(w, 0, 1), -12, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 3, 0), -12, delta=0.6)

    def test_fractions_of_a_bar(self):
        self.ok("auto k gain set 1 0 ; auto k gain set 1.5 -12")
        w, _ = self.render(4)
        self.assertAlmostEqual(self.gain_db(w, 0, 8), -12, delta=1.5)
        self.assertAlmostEqual(self.gain_db(w, 0, 12), -12, delta=0.6)

    def test_step_jumps_at_the_points(self):
        self.ok("auto k gain set 1 0 ; auto k gain set 2 -12 ; auto k gain shape step")
        w, _ = self.render(4)
        self.assertAlmostEqual(self.gain_db(w, 0, 15), 0, delta=0.3)
        self.assertAlmostEqual(self.gain_db(w, 1, 1), -12, delta=0.6)

    def test_the_set_gain_is_the_base_when_the_view_is_the_pattern(self):
        self.ok("auto k gain set 1 -12 ; view pattern ; loop 1")
        w, _ = self.render(1)
        self.assertAlmostEqual(self.gain_db(w, 0, 1), 0, delta=0.3)

    def test_a_lock_sounds_over_the_automation(self):
        self.ok("auto k gain set 1 -12 ; view pattern ; loop 1 ; track k step 4 gain 0")
        self.ok("view song ; loop 1 4")
        w, _ = self.render(1)
        self.assertAlmostEqual(self.gain_db(w, 0, 2), -12, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 0, 3), 0, delta=0.6)
        self.assertAlmostEqual(self.gain_db(w, 0, 4), -12, delta=0.6)

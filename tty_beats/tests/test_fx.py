"""Plugins and insert effects, synth tracks, MIDI tracks."""
import os
import re

from tbtest import TbTest, SR, step_frames, write_wav

STEP = int(step_frames())
EFFECTS = ["bitcrush", "comp", "delay", "drive", "eq", "filter", "gain", "zerficker"]


class Plugins(TbTest):
    def test_list(self):
        text = self.ok("plugin list")
        for name in EFFECTS + ["poly"]:
            self.assertRegex(text, rf"(?m)^{name} - ")
        self.assertIn("poly - (instrument)", text)
        self.assertNotIn("(instrument) Compressor", text)

    def test_info_lists_params_with_range_unit_and_default(self):
        text = self.ok("plugin info delay")
        self.assertRegex(text, r"time  \(Time: 1\.\.4000 ms, default 375, or a note value")
        self.assertRegex(text, r"feedback  \(Feedback: 0\.\.95 %, default 35\)")

    def test_info_for_an_unknown_plugin(self):
        self.assertIn("unknown plugin 'nosuch'", self.err("plugin info nosuch"))
        self.err("plugin info")
        self.err("plugin frobnicate")

    def test_every_plugin_stays_sane_at_the_edges_of_its_ranges(self):
        # defaults, then every param at its minimum and at its maximum: a render must not blow up
        self.tone("t.wav", 220, 20000, 0.5)
        self.ok("track add tt t.wav X" + "." * 15)
        for name in EFFECTS:
            info = self.ok(f"plugin info {name}")
            params = re.findall(r"^  (\w+)  \(.*?: (-?[\d.]+)\.\.(-?[\d.]+) ", info, re.M)
            self.assertTrue(params, name)
            self.ok(f"track tt fx add {name}")
            w = self.render(1)[0]
            self.assertLess(w.peak(), 50, f"{name} at its defaults")
            for edge, which in (("minimum", 1), ("maximum", 2)):
                self.ok(f"track tt fx {name} " + " ".join(f"{p}={(lo, hi)[which - 1]}" for p, lo, hi in params))
                w = self.render(1)[0]
                self.assertLess(w.peak(), 50, f"{name} at its {edge}")
            self.ok(f"track tt fx rm {name}")


class Zerficker(TbTest):
    """Der Maechtige Zerficker: rows with a route (0 off, the default; 1 on; 2 select), a mix and a multifilter,
    and a main selector that picks one of the rows on select."""
    def setUp(self):
        super().setUp()
        self.tone("t.wav", 220, 20000, 0.5)
        self.ok("track add tt t.wav X" + "." * 15)

    def level(self):
        w = self.render(1)[0]
        return w.level(200, 15000)

    def test_every_row_is_off_at_first(self):
        clean = self.level()
        self.ok("track tt fx add zerficker")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)

    def test_there_are_at_least_ten_groups_each_with_route_mix_and_filter(self):
        info = self.ok("plugin info zerficker")
        groups = set(re.findall(r"^  (\w+)_route  ", info, re.M))
        self.assertGreaterEqual(len(groups), 10)
        for g in groups:
            self.assertRegex(info, rf"(?m)^  {g}_mix  ")
            self.assertRegex(info, rf"(?m)^  {g}_filter  ")
            self.assertRegex(info, rf"(?m)^  {g}_gain  ")
        self.assertRegex(info, r"(?m)^  main_select  ")

    def test_switching_a_stage_on_changes_the_sound_and_mix_zero_does_not(self):
        self.ok("track tt fx add zerficker")
        clean = self.level()
        self.ok("track tt fx 1 clip_thresh=-30 clip_route=1")
        self.assertGreater(self.level(), clean * 1.5)  # a hard clip at -30 dB, made up: a loud square
        self.ok("track tt fx 1 clip_mix=0")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)
        self.ok("track tt fx 1 clip_mix=100 clip_route=0")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)

    def test_main_mix_blends_the_whole_chain_with_the_input(self):
        self.ok("track tt fx add zerficker")
        clean = self.level()
        self.ok("track tt fx 1 clip_thresh=-30 clip_route=1")
        wet = self.level()
        self.assertGreater(wet, clean * 1.5)
        self.ok("track tt fx 1 main_mix=0")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)
        self.ok("track tt fx 1 main_mix=50")
        self.assertAlmostEqual(self.level(), (clean + wet) / 2, delta=clean * 0.05)

    def test_the_selector_picks_one_of_the_rows_on_select(self):
        self.ok("track tt fx add zerficker")
        clean = self.level()
        self.ok("track tt fx 1 clip_thresh=-30 clip_route=2 crush_route=2 crush_bits=1")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)  # 0: none of the select rows
        self.ok("track tt fx 1 main_select=1")  # the first select row: the clip, a loud square
        first = self.level()
        self.assertGreater(first, clean * 1.5)
        self.ok("track tt fx 1 main_select=2")  # the second one: the 1-bit crush
        self.assertNotAlmostEqual(self.level(), first, delta=first * 0.01)
        self.ok("track tt fx 1 main_select=3")  # wraps around: the clip again
        self.assertAlmostEqual(self.level(), first, delta=first * 0.01)

    def test_a_row_can_be_turned_down_and_up(self):
        self.ok("track tt fx add zerficker clip_thresh=-30 clip_route=1")
        loud = self.level()
        self.ok("track tt fx 1 clip_gain=-20")
        self.assertLess(self.level(), loud * 0.2)
        self.assertGreater(self.level(), 0)
        self.ok("track tt fx 1 clip_gain=6")  # and louder: the wet signal is made up by 6 dB
        self.assertGreater(self.level(), loud * 0.99)
        self.assertIn("clamped, range -60..12", self.ok("track tt fx 1 clip_gain=20"))

    def test_the_chop_shape_blends_sine_saw_and_pulse_and_the_phase_shifts_it(self):
        self.ok("track tt fx add zerficker chop_route=1 chop_rate=125ms chop_depth=100")
        clean = self.level()
        self.ok("track tt fx 1 chop_route=0")
        clean = self.render(1)[0].level(1200, 1800)
        self.ok("track tt fx 1 chop_route=1")
        levels = []
        for shape in (0, 50, 100):  # a quarter into the cycle the gate is at 0.5, 0.75 and 1
            self.ok(f"track tt fx 1 chop_shape={shape}")
            levels.append(self.render(1)[0].level(1200, 1800))
        self.assertLess(levels[0], levels[1] * 0.85)
        self.assertLess(levels[1], levels[2] * 0.9)
        self.assertAlmostEqual(levels[2], clean, delta=clean * 0.1)
        self.ok("track tt fx 1 chop_phase=50")  # the pulse starts closed
        self.assertLess(self.render(1)[0].level(1500, 2500), clean * 0.1)

    def test_the_chop_sits_in_the_song(self):
        # 300 ms does not divide the bar: a free gate would start the second render somewhere else
        self.ok("track tt fx add zerficker chop_route=1 chop_rate=300ms chop_depth=100 chop_shape=0")
        first = self.render(1)[0]
        second = self.render(1)[0]
        self.assertLess(max(abs(a - b) for a, b in zip(first.L[:30000], second.L[:30000])), 0.01)
        self.assertGreater(first.level(0, 500), first.level(3000, 3500) * 1.3)  # (the gate is open at the start of the song)

    def test_the_chop_rate_takes_note_values_and_bars(self):
        self.ok("track tt fx add zerficker")
        self.assertIn("4000", self.ok("track tt fx 1 chop_rate=2/1"))  # two bars at 120 bpm, in ms
        self.assertIn("250", self.ok("track tt fx 1 chop_rate=1/8"))

    def test_every_multifilter_value_is_another_filter(self):
        self.ok("track tt fx add zerficker clip_route=1 clip_thresh=0")  # (a clip that does nothing, the filter is the point)
        clean = self.level()
        levels = set()
        for n in range(1, 25):
            self.ok(f"track tt fx 1 clip_filter={n}")
            levels.add(round(self.level(), 3))
        self.assertGreater(len(levels), 18)  # (24 values, nearly all of them sound different)
        self.assertTrue(any(abs(l - clean) > clean * 0.2 for l in levels))
        self.ok("track tt fx 1 clip_filter=0")
        self.assertAlmostEqual(self.level(), clean, delta=clean * 0.01)

    def test_the_output_never_goes_over_full_scale(self):
        self.ok("track tt fx add zerficker drive_route=1 drive_amount=48 main_gain=12 fold_route=1 grit_route=1 grit_filter=7")
        self.assertLessEqual(self.render(1)[0].peak(), 1.0)

    def test_the_repeater_loops_what_came_before_it_was_switched_on(self):
        self.click("c.wav", 400, 0.8)
        self.ok("track add cc c.wav xx..............")
        self.ok("track cc fx add zerficker repeat_size=250ms repeat_decay=100")
        self.ok("track cc step 2 fx 1 repeat_route 1")  # on from the second hit, the loop holds the first click
        w = self.render(1)[0]
        self.assertGreaterEqual(len(w.onsets()), 6)  # (two hits without it)


class FxManagement(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav x...")

    def fx(self, track="a"):
        return self.track(track)["fx"]

    def test_add_with_params(self):
        text = self.ok("track a fx add comp threshold=-20 ratio=8 attack=5ms")
        self.assertIn("fx a 1 comp added", text)
        self.assertIn("threshold = -20 dB", text)
        p = self.fx()[0]["params"]
        self.assertEqual((p["threshold"], p["ratio"], p["attack"]), (-20, 8, 5))
        self.assertEqual(p["knee"], 6)  # the rest stays at the default

    def test_add_appends(self):
        self.ok("track a fx add gain ; track a fx add comp ; track a fx add filter")
        self.assertEqual([f["plugin"] for f in self.fx()], ["gain", "comp", "filter"])

    def test_list(self):
        self.assertIn("no fx on a", self.ok("track a fx"))
        self.ok("track a fx add comp ; track a fx add filter")
        lines = self.ok("track a fx").splitlines()
        self.assertTrue(lines[0].startswith("1 comp threshold=-18dB ratio=4"))
        self.assertTrue(lines[1].startswith("2 filter "))
        self.assertIn("    fx 1 comp", self.ok("status"))

    def test_detail_shows_values_ranges_and_defaults(self):
        self.ok("track a fx add comp ratio=8")
        text = self.ok("track a fx comp")
        self.assertIn("ratio = 8  (Ratio: 1..20 ratio, default 4)", text)
        self.assertIn("change: track a comp <param> <value>", text)

    def test_unknown_plugin_param_and_instrument(self):
        self.assertIn("unknown plugin 'nosuch'", self.err("track a fx add nosuch"))
        text = self.err("track a fx add comp bogus=1")
        self.assertIn("has no param 'bogus'", text)
        self.assertIn("threshold", text)  # lists the params
        self.assertIn("is an instrument", self.err("track a fx add poly"))
        self.assertEqual(self.fx(), [])

    def test_all_ways_to_set_a_param(self):
        self.ok("track a fx add comp")
        for cmd, want in [("track a fx comp ratio 6", 6), ("track a fx comp ratio=7", 7), ("track a comp ratio 8", 8),
                          ("a comp ratio 9", 9), ("fx a comp ratio 10", 10), ("comp ratio 11", 11),
                          ("track a fx 1 ratio 12", 12), ("t a fx comp ratio 13", 13)]:
            self.ok(cmd)
            self.assertEqual(self.fx()[0]["params"]["ratio"], want, cmd)

    def test_several_params_at_once(self):
        self.ok("track a fx add comp")
        self.ok("track a comp ratio 6 attack 2")
        self.ok("track a comp knee=3 makeup=2")
        p = self.fx()[0]["params"]
        self.assertEqual((p["ratio"], p["attack"], p["knee"], p["makeup"]), (6, 2, 3, 2))

    def test_values_take_units_and_relative_forms(self):
        self.ok("track a fx add filter")
        self.ok("track a filter cutoff 2k")
        self.assertEqual(self.fx()[0]["params"]["cutoff"], 2000)
        self.ok("track a filter cutoff +=500")
        self.assertEqual(self.fx()[0]["params"]["cutoff"], 2500)
        self.ok("track a filter cutoff 300hz")
        self.assertEqual(self.fx()[0]["params"]["cutoff"], 300)

    def test_values_are_clamped_and_it_says_so(self):
        self.ok("track a fx add comp")
        text = self.ok("track a comp ratio 100")
        self.assertIn("clamped, range 1..20", text)
        self.assertEqual(self.fx()[0]["params"]["ratio"], 20)
        self.ok("track a comp ratio -5")
        self.assertEqual(self.fx()[0]["params"]["ratio"], 1)

    def test_bad_values(self):
        self.ok("track a fx add comp")
        self.err("track a comp ratio loud")
        self.err("track a comp bogus 1")
        self.err("track a comp bogus")
        self.assertEqual(self.fx()[0]["params"]["ratio"], 4)

    def test_remove_by_name_and_position(self):
        self.ok("track a fx add gain ; track a fx add comp ; track a fx add filter")
        self.assertEqual(self.ok("track a fx rm comp"), "fx a comp removed\n")
        self.assertEqual([f["plugin"] for f in self.fx()], ["gain", "filter"])
        self.ok("track a fx rm 1")
        self.assertEqual([f["plugin"] for f in self.fx()], ["filter"])
        self.assertIn("no effect 'comp' there", self.err("track a fx rm comp"))
        self.assertIn("no effect at position 3", self.err("track a fx rm 3"))

    def test_clear(self):
        self.ok("track a fx add gain ; track a fx add comp")
        self.assertEqual(self.ok("track a fx clear"), "fx a cleared\n")
        self.assertEqual(self.fx(), [])

    def test_move(self):
        self.ok("track a fx add gain ; track a fx add comp ; track a fx add filter")
        self.ok("track a fx move filter 1")
        self.assertEqual([f["plugin"] for f in self.fx()], ["filter", "gain", "comp"])
        self.ok("track a fx move 1 3")
        self.assertEqual([f["plugin"] for f in self.fx()], ["gain", "comp", "filter"])
        self.ok("track a fx move gain 99")  # clamped to the end
        self.assertEqual([f["plugin"] for f in self.fx()][-1], "gain")

    def test_bypass(self):
        self.ok("track a fx add comp")
        self.assertEqual(self.ok("track a fx comp bypass"), "fx a comp bypass on\n")
        self.assertTrue(self.fx()[0]["bypass"])
        self.assertIn("comp [bypass]", self.ok("status"))
        self.ok("track a fx comp bypass off")
        self.assertFalse(self.fx()[0]["bypass"])
        self.ok("track a fx comp bypass on")
        self.ok("track a fx comp bypass")
        self.assertTrue(self.fx()[0]["bypass"])

    def test_effects_are_per_track(self):
        self.ok("track add b click.wav")
        self.ok("track a fx add comp ; track b fx add filter")
        self.assertEqual([f["plugin"] for f in self.fx("a")], ["comp"])
        self.assertEqual([f["plugin"] for f in self.fx("b")], ["filter"])

    def test_removing_a_track_removes_its_effects(self):
        self.ok("track a fx add comp")
        self.ok("track rm a ; track add a click.wav")
        self.assertEqual(self.fx(), [])

    def test_name_shortcut_needs_a_unique_effect(self):
        self.ok("track add b click.wav")
        self.ok("track a fx add comp ; track b fx add comp")
        self.assertIn("'comp' is ambiguous", self.err("comp ratio 4"))
        self.ok("track b fx rm comp")
        self.ok("comp ratio 4")

    def test_the_gain_plugin_does_not_shadow_track_gain(self):
        self.ok("track a fx add gain")
        self.ok("track a gain -3")
        self.assertEqual(self.track("a")["gain_db"], -3)
        self.assertEqual(self.fx()[0]["params"]["gain"], 0)
        self.ok("track a fx gain gain -6")
        self.assertEqual(self.fx()[0]["params"]["gain"], -6)

    def test_effect_changes_can_be_undone(self):
        self.ok("track a fx add comp")
        self.ok("track a comp ratio 8")
        self.ok("undo")
        self.assertEqual(self.fx()[0]["params"]["ratio"], 4)
        self.ok("undo")
        self.assertEqual(self.fx(), [])
        self.ok("redo ; redo")
        self.assertEqual(self.fx()[0]["params"]["ratio"], 8)

    def test_master_effects(self):
        self.assertIn("no fx on master", self.ok("master fx"))
        self.ok("master fx add comp threshold=-10")
        self.ok("master comp ratio 3")
        self.ok("master fx comp release 200")
        m = self.status()["master"]["fx"][0]
        self.assertEqual((m["plugin"], m["params"]["threshold"], m["params"]["ratio"], m["params"]["release"]),
                         ("comp", -10, 3, 200))
        self.assertIn("fx 1 comp", self.ok("status"))
        self.ok("master fx comp bypass")
        self.assertTrue(self.status()["master"]["fx"][0]["bypass"])
        self.ok("master fx rm comp")
        self.assertEqual(self.status()["master"]["fx"], [])
        self.err("master fx add poly")

    def test_changing_effects_while_playing_does_not_stop_the_transport(self):
        self.ok("play ; track a fx add comp ; track a comp ratio 6 ; track a fx rm comp")
        self.assertTrue(self.status()["playing"])


class NoteValues(TbTest):
    """Time and rate params also take 1/8, 1/4d, 1/8t (they follow the tempo) or 0.5hz."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav x...")
        self.ok("track a fx add delay")

    def time(self):
        return self.track("a")["fx"][0]["params"]["time"]

    def test_note_value_gives_milliseconds_at_the_tempo(self):
        text = self.ok("track a delay time 1/8")
        self.assertIn("1/8 (250 ms at 120 bpm)", text)
        self.assertEqual(self.time(), 250)
        self.ok("track a delay time 1/4d")
        self.assertEqual(self.time(), 750)
        self.ok("track a delay time 1/8t")
        self.assertAlmostEqual(self.time(), 500 / 3, places=2)

    def test_it_follows_the_tempo(self):
        self.ok("track a delay time 1/8")
        self.ok("tempo 60")
        self.assertEqual(self.time(), 500)
        self.ok("tempo 240")
        self.assertEqual(self.time(), 125)
        self.assertIn("time=1/8", self.ok("track a fx"))  # still shown as the note value

    def test_a_plain_value_stops_following(self):
        self.ok("track a delay time 1/8")
        self.ok("track a delay time 300")
        self.ok("tempo 60")
        self.assertEqual(self.time(), 300)
        self.assertIn("time=300ms", self.ok("track a fx"))

    def test_hz_for_a_ms_param(self):
        self.ok("track a delay time 4hz")
        self.assertEqual(self.time(), 250)
        self.ok("track a delay time 0.5hz")
        self.assertEqual(self.time(), 2000)
        self.ok("tempo 60")
        self.assertEqual(self.time(), 2000)  # a free rate does not follow the tempo

    def test_in_the_same_batch_as_a_tempo_change(self):
        self.ok("tempo 60 ; track a delay time 1/8")
        self.assertEqual(self.time(), 500)

    def test_at_creation(self):
        self.ok("track a fx rm delay ; track a fx add delay time=1/16")
        self.assertEqual(self.time(), 125)

    def test_value_is_clamped_to_the_range(self):
        self.ok("tempo 20")  # a beat is 3000 ms, 1/1 is 12000 ms: above the maximum of 4000
        self.ok("track a delay time 1/1")
        self.assertEqual(self.time(), 4000)

    def test_params_without_the_flag_reject_note_values(self):
        self.assertIn("takes no note values", self.err("track a delay feedback 1/8"))
        self.ok("track a fx add filter")
        self.err("track a filter cutoff 1/8")

    def test_bad_note_values(self):
        self.assertIn("bad note value", self.err("track a delay time 1/x"))
        self.err("track a delay time 1/0")

    def test_other_synced_params(self):
        self.ok("track a fx add comp release=1/16")
        self.assertEqual(self.track("a")["fx"][1]["params"]["release"], 125)

    def test_lfo_rates_use_the_same_syntax(self):
        self.ok("lfo add w sine 1/8t")
        self.ok("lfo w rate 1/4d")
        self.ok("lfo w rate 0.3hz")
        self.assertEqual(self.lfo("w")["rate"], "0.3hz")


class EffectSound(TbTest):
    """The plugins do what they say (direction and rough size, not exact values)."""

    def setUp(self):
        super().setUp()
        self.click("dc.wav", 6000, 0.5)
        self.ok("track add a dc.wav X" + "." * 15)

    def level(self, a=3000, b=5000):
        return self.render()[0].mean(a, b)

    def test_gain_plugin(self):
        self.ok("track a fx add gain gain=-6")
        self.assertAlmostEqual(self.level(), 0.5 * 10 ** (-6 / 20), places=2)

    def test_bypass_is_like_no_effect(self):
        self.ok("track a fx add gain gain=-12")
        self.ok("track a fx gain bypass")
        self.assertAlmostEqual(self.level(), 0.5, places=3)
        self.ok("track a fx gain bypass off")
        self.assertAlmostEqual(self.level(), 0.5 * 10 ** (-12 / 20), places=2)

    def test_effects_work_in_series(self):
        self.ok("track a fx add gain gain=-6 ; track a fx add gain gain=-6")
        self.assertAlmostEqual(self.level(), 0.5 * 0.25, places=2)

    def test_master_effect(self):
        self.ok("master fx add gain gain=-6")
        self.assertAlmostEqual(self.level(), 0.5 * 10 ** (-6 / 20), places=2)

    def test_effect_after_track_gain(self):
        self.ok("track a gain -6 ; track a fx add gain gain=-6")
        self.assertAlmostEqual(self.level(), 0.5 * 0.25, places=2)

    def test_filter_modes(self):
        self.tone("low.wav", 100, 12000, 0.5)
        self.tone("high.wav", 8000, 12000, 0.5)
        self.ok("track a sample low.wav")
        self.ok("track a fx add filter mode=0 cutoff=1000 reso=0")  # lowpass
        low_passes_low = self.level(6000, 8000)
        self.ok("track a sample high.wav")
        low_passes_high = self.level(6000, 8000)
        self.ok("track a fx filter mode 1")  # highpass
        high_passes_high = self.level(6000, 8000)
        self.ok("track a sample low.wav")
        high_passes_low = self.level(6000, 8000)
        self.assertGreater(low_passes_low, 0.25)
        self.assertLess(low_passes_high, 0.05)
        self.assertGreater(high_passes_high, 0.25)
        self.assertLess(high_passes_low, 0.05)

    def test_compressor_reduces_loud_signals(self):
        plain = self.level()
        self.ok("track a fx add comp threshold=-30 ratio=20 attack=0.1 makeup=0 knee=0")
        self.assertLess(self.level(), plain * 0.5)

    def test_compressor_makeup_gain(self):
        self.ok("track a fx add comp threshold=0 makeup=6")  # nothing above the threshold
        self.assertAlmostEqual(self.level(), 0.5 * 10 ** (6 / 20), delta=0.02)

    def test_eq_low_cut(self):
        self.tone("low.wav", 50, 12000, 0.5)
        self.ok("track a sample low.wav")
        plain = self.level(6000, 9000)
        self.ok("track a fx add eq low_gain=-24")
        self.assertLess(self.level(6000, 9000), plain * 0.3)

    def test_drive_adds_level_to_a_quiet_signal(self):
        self.tone("quiet.wav", 440, 12000, 0.05)
        self.ok("track a sample quiet.wav")
        plain = self.level(6000, 9000)
        self.ok("track a fx add drive drive=30 tone=20000 output=0 mix=100")
        self.assertGreater(self.level(6000, 9000), plain * 3)

    def test_drive_mix_zero_is_dry(self):
        self.tone("quiet.wav", 440, 12000, 0.05)
        self.ok("track a sample quiet.wav")
        plain = self.level(6000, 9000)
        self.ok("track a fx add drive drive=30 mix=0")
        self.assertAlmostEqual(self.level(6000, 9000), plain, delta=0.003)

    def test_bitcrush_changes_the_signal(self):
        self.tone("t.wav", 440, 12000, 0.3)
        self.ok("track a sample t.wav")
        plain = self.render()[0]
        self.ok("track a fx add bitcrush bits=2 downsample=1 mix=100")
        crushed = self.render()[0]
        self.assertNotEqual(plain.L[6000:6500], crushed.L[6000:6500])

    def test_counted_params_take_whole_numbers_only(self):
        self.assertRegex(self.ok("plugin info bitcrush"), r"bits  \(Bits: 1\.\.24 bits, default 8, whole numbers\)")
        self.assertIn("bits = 4 bits", self.ok("track a fx add bitcrush bits=3.7"))
        self.assertIn("bits = 5 bits", self.ok("track a fx 1 bits 4.5"))
        self.ok("track add s synth poly")
        self.assertIn("voices = 2 voices", self.ok("track s fx 1 voices 2.4"))

    def test_delay_makes_an_echo_at_the_note_value(self):
        self.click("tick.wav", 400, 0.5)
        self.ok("track a sample tick.wav")
        self.ok("track a fx add delay time=1/8 feedback=0 mix=100 damp=20000")
        on = self.render()[0].onsets()
        self.assertEqual(len(on), 2)
        self.assertAlmostEqual(on[1] - on[0], 12000, delta=400)  # an eighth at 120 bpm
        self.ok("tempo 60")
        on = self.render()[0].onsets()
        self.assertAlmostEqual(on[1] - on[0], 24000, delta=400)

    def test_delay_feedback_repeats(self):
        self.click("tick.wav", 400, 0.5)
        self.ok("track a sample tick.wav")
        self.ok("track a fx add delay time=1/8 feedback=50 mix=100 damp=20000")
        self.assertGreater(len(self.render()[0].onsets()), 3)


class SynthTracks(TbTest):
    def setUp(self):
        super().setUp()
        self.click()

    def pure(self, extra=""):
        """A sine without filter or envelope movement, so the pitch can be counted."""
        self.ok("track lead poly wave1=3 mix=0 cutoff=20000 reso=0 env=0 attack=1 sustain=100 release=5 gain=0 " + extra)

    def freq(self):
        return self.render()[0].freq(20000, 80000)

    def test_add(self):
        self.assertEqual(self.ok("track add lead synth poly x:c3..."), "track 1 lead added\n")
        t = self.track("lead")
        self.assertEqual(t["kind"], "synth")
        self.assertEqual([f["plugin"] for f in t["fx"]], ["poly"])
        self.assertEqual(t["pattern"], "x:c3...")
        self.assertIn("lead  synth poly", self.ok("status"))

    def test_add_free_synth(self):
        self.ok("track add free lead synth poly x:c3...")
        self.assertTrue(self.track("lead")["free"])

    def test_instrument_must_be_an_instrument(self):
        self.assertIn("is an effect, not an instrument", self.err("track add lead synth comp"))
        self.assertIn("unknown plugin", self.err("track add lead synth nosuch"))
        self.assertIn("missing instrument", self.err("track add lead synth"))
        self.assertEqual(self.status()["tracks"], [])

    def test_instrument_params_work_like_effect_params(self):
        self.ok("track add lead synth poly")
        self.ok("lead poly cutoff 800")
        self.ok("track lead fx poly cutoff 900")
        self.assertEqual(self.track("lead")["fx"][0]["params"]["cutoff"], 900)
        self.ok("lead fx 1 reso 40")
        self.assertEqual(self.track("lead")["fx"][0]["params"]["reso"], 40)

    def test_the_instrument_stays_first(self):
        self.ok("track add lead synth poly")
        self.assertIn("is the instrument of lead", self.err("track lead fx rm 1"))
        self.assertIn("is the instrument of lead", self.err("track lead fx rm poly"))
        self.ok("track lead fx add gain ; track lead fx add comp")
        self.assertEqual([f["plugin"] for f in self.track("lead")["fx"]], ["poly", "gain", "comp"])
        self.assertIn("is the instrument", self.err("track lead fx move poly 2"))
        self.ok("track lead fx move comp 1")  # cannot go before the instrument
        self.assertEqual([f["plugin"] for f in self.track("lead")["fx"]], ["poly", "comp", "gain"])
        self.ok("track lead fx clear")
        self.assertEqual([f["plugin"] for f in self.track("lead")["fx"]], ["poly"])

    def test_change_the_instrument(self):
        self.ok("track add lead synth poly")
        self.ok("lead poly cutoff 800")
        self.ok("track lead fx add gain")
        self.ok("track lead synth poly")
        self.assertEqual([f["plugin"] for f in self.track("lead")["fx"]], ["poly", "gain"])
        self.assertIn("is an effect", self.err("track lead synth comp"))

    def test_sample_track_becomes_a_synth_track_and_back(self):
        self.ok("track add a click.wav x... ; track a fx add gain")
        self.ok("track a synth poly")
        t = self.track("a")
        self.assertEqual((t["kind"], [f["plugin"] for f in t["fx"]]), ("synth", ["poly", "gain"]))
        self.ok("track a sample click.wav")
        t = self.track("a")
        self.assertEqual((t["kind"], [f["plugin"] for f in t["fx"]]), ("sample", ["gain"]))

    def test_note_pitch(self):
        self.ok("track add lead synth poly x:a4" + "." * 15)
        self.pure()
        self.assertAlmostEqual(self.freq(), 440, delta=440 * 0.02)

    def test_x_without_a_note_plays_the_root_note(self):
        self.ok("track add lead synth poly x" + "." * 15)
        self.pure()
        self.assertAlmostEqual(self.freq(), 261.63, delta=261.63 * 0.02)  # c4
        self.ok("track lead note a3")
        self.assertAlmostEqual(self.freq(), 220, delta=220 * 0.02)

    def test_track_pitch_transposes_the_notes(self):
        self.ok("track add lead synth poly x:a4" + "." * 15)
        self.pure()
        self.ok("track lead pitch 12")
        self.assertAlmostEqual(self.freq(), 880, delta=880 * 0.02)

    def test_track_pitch_is_continuous_not_rounded_to_notes(self):
        self.ok("track add lead synth poly x:a4" + "." * 15)
        self.pure()
        self.ok("track lead pitch 0.5")
        self.assertAlmostEqual(self.freq(), 440 * 2 ** (0.5 / 12), delta=440 * 0.008)  # 452.9, not 440 or 466

    def test_an_lfo_on_the_pitch_bends_a_sounding_note(self):
        self.ok("track add lead synth poly x:a4(16)" + "." * 15)
        self.pure()
        self.ok("lfo add vib square 1 ; lfo vib to lead pitch 12")
        w = self.render(bars=1)[0]
        hi, lo = w.freq(10000, 40000), w.freq(STEP * 12, STEP * 15)
        self.assertNotAlmostEqual(hi, lo, delta=100)

    def stack(self, extra):
        if self.status()["tracks"]:
            self.ok("track rm lead")
        self.ok("track add lead synth poly x:a4(16)" + "." * 15)
        self.pure(extra)
        return self.render(bars=1)[0]

    def test_voices_stack_in_phase_and_are_normalised(self):
        one = self.stack("voices=1").peak()
        self.assertAlmostEqual(self.stack("voices=4 detune=0").peak() / one, 2, delta=0.1)  # 4 / sqrt(4)
        self.assertAlmostEqual(self.stack("voices=16 detune=0").peak() / one, 4, delta=0.2)

    def test_detune_fans_the_stack_out_so_it_beats(self):
        w = self.stack("voices=2 detune=50")  # +-50 cents: 25 Hz beat, the voices cancel after 20 ms
        means = [w.mean(i * 480, (i + 1) * 480) for i in range(40, 200)]
        self.assertLess(min(means), max(means) * 0.3)
        w = self.stack("voices=2 detune=0")
        means = [w.mean(i * 480, (i + 1) * 480) for i in range(40, 200)]
        self.assertGreater(min(means), max(means) * 0.9)

    def test_chaos_detunes_the_voices_against_each_other(self):
        w = self.stack("voices=3 detune=0 chaos=100")
        means = [w.mean(i * 480, (i + 1) * 480) for i in range(40, 400)]
        self.assertLess(min(means), max(means) * 0.5)

    def test_phase_starts_the_voices_at_different_phases(self):
        aligned = self.stack("voices=8 detune=0 phase=0").peak()
        spread = self.stack("voices=8 detune=0 phase=100").peak()
        self.assertLess(spread, aligned * 0.8)

    def test_a_note_sounds_until_the_next_one(self):
        self.ok("track add lead synth poly x:a4" + "." * 7 + "x:a3" + "." * 7)
        self.pure()
        w = self.render()[0]
        self.assertAlmostEqual(w.freq(20000, 40000), 440, delta=440 * 0.02)
        self.assertAlmostEqual(w.freq(8 * STEP + 20000, 8 * STEP + 40000), 220, delta=220 * 0.02)
        self.assertGreater(w.mean(7 * STEP, 8 * STEP), 0.1)  # still sounding before the second note

    def test_note_length_in_steps(self):
        self.ok("track add lead synth poly x:a4(2)" + "." * 15)
        self.pure()
        w = self.render()[0]
        self.assertGreater(w.mean(STEP, 2 * STEP), 0.1)
        self.assertLess(w.mean(2 * STEP + 3000, 3 * STEP), 0.002)  # released (5 ms)

    def test_note_length_in_ms(self):
        self.ok("track add lead synth poly x:a4(100ms)" + "." * 15)
        self.pure()
        w = self.render()[0]
        self.assertGreater(w.mean(2000, 4000), 0.1)
        self.assertLess(w.mean(6000, 12000), 0.002)

    def test_rests_are_silent(self):
        self.ok("track add lead synth poly " + "." * 16)
        self.assertEqual(self.render()[0].peak(), 0)

    def test_mute(self):
        self.ok("track add lead synth poly x:a4" + "." * 15)
        self.pure()
        self.ok("track lead mute")
        self.assertEqual(self.render()[0].peak(), 0)

    def test_chords_play_all_notes(self):
        self.ok("track add lead synth poly x:c4" + "." * 15)
        self.pure()
        one = self.render()[0].mean(20000, 40000)
        self.ok("track lead pattern x:c4,e4,g4" + "." * 15)
        three = self.render()[0].mean(20000, 40000)
        self.assertGreater(three, one * 1.2)

    def test_synth_track_effects_apply(self):
        self.ok("track add lead synth poly x:a4" + "." * 15)
        self.pure()
        plain = self.render()[0].mean(20000, 40000)
        self.ok("track lead fx add gain gain=-12")
        self.assertAlmostEqual(self.render()[0].mean(20000, 40000), plain * 10 ** (-12 / 20), delta=plain * 0.03)


class MidiTracks(TbTest):
    """MIDI output itself is covered by the unit tests (it needs JACK); here the commands."""

    def setUp(self):
        super().setUp()
        self.click()

    def test_add(self):
        self.assertEqual(self.ok("track add ext midi 3 x:c2...x:g2..."), "track 1 ext added\n")
        t = self.track("ext")
        self.assertEqual((t["kind"], t["channel"], t["pattern"]), ("midi", 3, "x:c2...x:g2..."))
        self.assertIn("ext  midi ch 3", self.ok("status"))

    def test_channels(self):
        for ch in [1, 16]:
            self.ok(f"track add m{ch} midi {ch}")
        for bad in ["0", "17", "x", "-1", "1.5"]:
            self.assertIn("bad MIDI channel", self.err(f"track add bad midi {bad}"), bad)
        self.assertIn("missing channel", self.err("track add bad midi"))
        self.assertEqual(len(self.status()["tracks"]), 2)

    def test_change_channel_and_kind(self):
        self.ok("track add ext midi 1")
        self.ok("track ext midi 10")
        self.assertEqual(self.track("ext")["channel"], 10)
        self.err("track ext midi 17")
        self.ok("track ext sample click.wav")
        self.assertEqual(self.track("ext")["kind"], "sample")
        self.ok("track ext midi 2")
        self.assertEqual((self.track("ext")["kind"], self.track("ext")["channel"]), ("midi", 2))

    def test_synth_to_midi_drops_the_instrument(self):
        self.ok("track add lead synth poly")
        self.ok("track lead midi 4")
        t = self.track("lead")
        self.assertEqual((t["kind"], t["fx"]), ("midi", []))

    def test_midi_tracks_make_no_sound(self):
        self.ok("track add ext midi 1 x:c4" + "." * 15)
        self.assertEqual(self.render()[0].peak(), 0)

    def test_root_note(self):
        self.ok("track add ext midi 1 x...")
        self.ok("track ext note c2")
        self.assertEqual(self.track("ext")["root"], "c2")


class ParamsAndSlots(TbTest):
    """A param without a value shows it; effects are addressed by name, number or name(number)."""

    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add bass click.wav x...")
        self.ok("track bass fx add filter cutoff=800 ; track bass fx add delay ; track bass fx add filter ; track bass fx add drive")
        self.ok("lfo add wobble")

    def test_a_param_without_a_value_shows_its_value_and_range(self):
        self.assertEqual(self.ok("bass delay time"), "bass delay time = 375  (Time: 1..4000 ms, default 375, or a note value: 1/8 1/4d 1/8t)\n")
        text = self.ok("bass 1 cutoff")
        self.assertIn("= 800", text)
        self.assertIn("20..20000 Hz, default 2000", text)

    def test_showing_a_param_changes_nothing(self):
        self.ok("bass delay time")
        self.ok("undo")  # undoes the last real edit (the lfo), not the show
        self.assertEqual(self.status()["lfos"], [])
        self.assertEqual(len(self.status()["tracks"][0]["fx"]), 4)

    def test_showing_a_synced_value(self):
        self.ok("bass delay time 1/8")
        self.assertIn("= 1/8 = ", self.ok("bass delay time"))

    def test_an_unknown_param_lists_the_params(self):
        text = self.err("bass drive nosuch")
        self.assertIn("has no param 'nosuch'", text)
        self.assertIn("tone", text)

    def test_track_and_master_values_show_without_a_value(self):
        self.ok("track bass gain -3 ; track bass pan 0.25 ; track bass pitch 2 ; master gain -1")
        self.assertEqual(self.ok("track bass gain"), "bass gain -3 dB\n")
        self.assertEqual(self.ok("track bass pan"), "bass pan 0.25\n")
        self.assertEqual(self.ok("track bass pitch"), "bass pitch 2 st\n")
        self.assertEqual(self.ok("master gain"), "master gain -1 dB\n")

    def test_a_slot_is_addressed_by_name_or_number(self):
        for ref in ("drive", "4", "fx 4", "fx drive"):
            self.assertIn("= 6", self.ok(f"bass {ref} drive"), ref)
        self.assertIn("= 800", self.ok("bass 1 cutoff"))

    def test_a_name_of_two_slots_must_be_given_as_a_number(self):
        text = self.err("bass filter cutoff")
        self.assertIn("slots 1, 3", text)
        self.assertIn("use the slot number", text)
        self.assertIn("= 2000", self.ok("bass 3 cutoff"))

    def test_the_brackets_of_the_listings_are_not_input(self):
        self.err("bass filter(3) cutoff")
        self.err("lfo wobble to bass drive(4) drive 3")

    def test_setting_with_an_ambiguous_name_changes_nothing(self):
        self.err("bass filter cutoff 500")
        self.assertEqual(self.status()["tracks"][0]["fx"][0]["params"]["cutoff"], 800)
        self.ok("bass 3 cutoff 500")
        self.assertEqual(self.status()["tracks"][0]["fx"][2]["params"]["cutoff"], 500)

    # ---- lfo targets

    def test_a_slot_lists_its_params_with_their_values(self):
        for ref in ("fx 4", "4", "drive", "fx drive"):
            text = self.err(f"lfo wobble to bass {ref}")
            self.assertIn("incomplete target", text, ref)
            self.assertIn("now 6dB · 0..36 dB, default 6", text, ref)
            self.assertIn("tone", text, ref)

    def test_all_slots_are_listed_by_name_and_number(self):
        for text in (self.err("lfo wobble to bass"), self.err("lfo wobble to bass fx")):
            for slot in ("filter(1)", "delay(2)", "filter(3)", "drive(4)"):
                self.assertIn(slot, text)
            self.assertIn("slot 3: filter", text)

    def test_listed_tracks_params_show_their_values(self):
        self.ok("track bass gain -4")
        self.assertIn("now -4", self.err("lfo wobble to bass"))

    def test_a_number_after_a_slot_is_part_of_the_target_not_an_amount(self):
        text = self.err("lfo wobble to bass fx 4")
        self.assertNotIn("missing amount", text)
        self.assertEqual(self.lfo("wobble")["routes"], [])

    def test_with_param_and_amount(self):
        self.ok("lfo wobble to bass fx 4 drive 3")
        self.ok("lfo wobble to bass 3 cutoff 500")
        self.ok("lfo wobble to bass 1 cutoff 100")
        targets = [r["target"] for r in self.lfo("wobble")["routes"]]
        self.assertEqual(targets, ["bass drive drive", "bass 3 cutoff", "bass 1 cutoff"])

    def test_a_missing_amount_shows_the_current_value(self):
        text = self.err("lfo wobble to bass 4 drive")
        self.assertIn("missing amount for bass drive drive", text)
        self.assertIn("now 6", text)

    def test_an_ambiguous_target_says_so(self):
        text = self.err("lfo wobble to bass filter cutoff 500")
        self.assertIn("slots 1, 3", text)
        self.assertEqual(self.lfo("wobble")["routes"], [])

    def test_unmap_takes_the_same_names(self):
        self.ok("lfo wobble to bass fx 4 drive 3")
        self.ok("lfo wobble unmap bass 4 drive")
        self.assertEqual(self.lfo("wobble")["routes"], [])

    def test_locks_take_the_same_names(self):
        self.ok("track bass step 1 fx 4 drive 12")
        self.assertEqual(self.track("bass")["locks"][0]["param"], "drive drive")


class Chords(TbTest):
    def test_a_chord_has_16_notes_at_most(self):
        self.click()
        self.ok("track add a click.wav")
        self.ok("track a pattern x:" + ",".join(["c3"] * 16))
        self.assertIn("bad step", self.err("track a pattern x:" + ",".join(["c3"] * 17)))

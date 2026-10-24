"""LFOs: setup, routes, their effect on the sound, the sidechain macro."""
import os

from tbtest import TbTest, SR, step_frames, write_wav

STEP = int(step_frames())
BEAT = 4 * STEP
BAR = 16 * STEP
DC = 0.25  # level of the constant sample at full velocity


class LfoSetup(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add a click.wav ; track add b click.wav")

    def test_add_defaults(self):
        self.assertEqual(self.ok("lfo add w"), "lfo w sine 1/4 added\n")
        l = self.lfo("w")
        self.assertEqual((l["shape"], l["rate"], l["depth"], l["phase"], l["polarity"]), ("sine", "1/4", 1, 0, "bi"))
        self.assertEqual((l["reset"], l["oneshot"], l["trigger"], l["routes"]), (False, False, "", []))

    def test_add_with_shape_and_rate(self):
        self.assertEqual(self.ok("lfo add w tri 1/8t"), "lfo w tri 1/8t added\n")
        self.assertEqual((self.lfo("w")["shape"], self.lfo("w")["rate"]), ("tri", "1/8t"))
        self.ok("lfo add x square 0.3hz")
        self.assertEqual(self.lfo("x")["rate"], "0.3hz")

    def test_all_shapes(self):
        for shape in ["sine", "tri", "saw", "sawdown", "square", "random"]:
            self.ok(f"lfo add l_{shape} {shape}")
        self.assertEqual(len(self.status()["lfos"]), 6)

    def test_bad_shape_lists_the_shapes(self):
        text = self.err("lfo add w wobbly")
        self.assertIn("unknown shape 'wobbly'", text)
        self.assertIn("sawdown", text)
        self.assertEqual(self.status()["lfos"], [])

    def test_bad_rates(self):
        for bad in ["1/8x", "0hz", "101hz", "abc", "1/128", "65"]:
            self.assertIn("bad rate", self.err(f"lfo add w sine {bad}"), bad)
        for good in ["1/16", "1/4", "1/2", "1", "2", "1/8t", "1/4d", "0.5hz", "10hz"]:
            self.ok(f"lfo add l{good.replace('/', '_').replace('.', '_')} sine {good}")

    def test_names_are_unique(self):
        self.ok("lfo add w")
        self.assertIn("taken by an lfo", self.err("lfo add W"))
        self.assertIn("taken by a track", self.err("lfo add a"))
        self.assertIn("bad name", self.err("lfo add play"))

    def test_an_lfo_can_be_addressed_by_its_name_alone(self):
        self.ok("lfo add wobble")
        self.ok("wobble rate 1/8")
        self.ok("wobble to a gain 3")
        l = self.lfo("wobble")
        self.assertEqual((l["rate"], l["routes"][0]["target"]), ("1/8", "a gain"))

    def test_remove(self):
        self.ok("lfo add w ; lfo add v")
        self.assertEqual(self.ok("lfo rm w"), "lfo w removed\n")
        self.assertEqual([l["name"] for l in self.status()["lfos"]], ["v"])
        self.assertIn("no lfo 'w'", self.err("lfo rm w"))

    def test_properties(self):
        self.ok("lfo add w")
        self.assertEqual(self.ok("lfo w shape square"), "w shape square\n")
        self.assertEqual(self.ok("lfo w rate 1/8"), "w rate 1/8\n")
        self.assertEqual(self.ok("lfo w depth 0.5"), "w depth 0.5\n")
        self.assertEqual(self.ok("lfo w phase 90"), "w phase 90\n")
        l = self.lfo("w")
        self.assertEqual((l["shape"], l["rate"], l["depth"], l["phase"]), ("square", "1/8", 0.5, 90))
        self.ok("lfo w depth +=0.25")
        self.assertEqual(self.lfo("w")["depth"], 0.75)

    def test_invalid_properties_change_nothing(self):
        self.ok("lfo add w tri 1/8")
        self.assertIn("unknown shape", self.err("lfo w shape blub"))
        self.assertIn("bad rate", self.err("lfo w rate blub"))
        self.err("lfo w depth x")
        self.err("lfo w polarity both")
        self.assertIn("unknown lfo property", self.err("lfo w colour red"))
        l = self.lfo("w")
        self.assertEqual((l["shape"], l["rate"]), ("tri", "1/8"))

    def test_depth_and_phase_are_clamped(self):
        self.ok("lfo add w")
        self.ok("lfo w depth 2")
        self.assertEqual(self.lfo("w")["depth"], 1)
        self.ok("lfo w depth -1")
        self.assertEqual(self.lfo("w")["depth"], 0)
        self.ok("lfo w phase 400")
        self.assertEqual(self.lfo("w")["phase"], 360)
        self.ok("lfo w phase -5")
        self.assertEqual(self.lfo("w")["phase"], 0)

    def test_switches(self):
        self.ok("lfo add w")
        self.assertEqual(self.ok("lfo w reset on"), "w reset on\n")
        self.assertEqual(self.ok("lfo w oneshot on"), "w oneshot on\n")
        self.assertEqual(self.ok("lfo w polarity uni"), "w polarity uni\n")
        l = self.lfo("w")
        self.assertEqual((l["reset"], l["oneshot"], l["polarity"]), (True, True, "uni"))
        self.ok("lfo w reset off ; lfo w oneshot off ; lfo w polarity bi")
        l = self.lfo("w")
        self.assertEqual((l["reset"], l["oneshot"], l["polarity"]), (False, False, "bi"))
        self.ok("lfo w reset")  # no argument: on
        self.assertTrue(self.lfo("w")["reset"])

    def test_trigger(self):
        self.ok("lfo add w")
        self.assertEqual(self.ok("lfo w trigger a"), "w trigger a\n")
        self.assertEqual(self.lfo("w")["trigger"], "a")
        self.ok("lfo w trigger off")
        self.assertEqual(self.lfo("w")["trigger"], "")
        self.assertIn("no track 'zzz'", self.err("lfo w trigger zzz"))

    def test_trigger_is_dropped_with_its_track(self):
        self.ok("lfo add w ; lfo w trigger a")
        self.ok("track rm a")
        self.assertEqual(self.lfo("w")["trigger"], "")

    def test_status_shows_modes(self):
        self.ok("lfo add sc sawdown 1/8 ; lfo sc trigger a ; lfo sc oneshot on ; lfo sc polarity uni")
        text = self.ok("status")
        self.assertIn("lfo sc  sawdown 1/8", text)
        self.assertIn("trigger a oneshot uni", text)

    # ---- routes
    def test_route_to_track_params(self):
        self.ok("lfo add w")
        self.assertEqual(self.ok("lfo w to a gain 6"), "w -> a gain 6\n")
        self.ok("lfo w to a pan 0.5 ; lfo w to b pitch 2 ; lfo w to master gain -3")
        targets = {r["target"]: r["amount"] for r in self.lfo("w")["routes"]}
        self.assertEqual(targets, {"a gain": 6, "a pan": 0.5, "b pitch": 2, "master gain": -3})

    def test_route_again_changes_the_amount(self):
        self.ok("lfo add w ; lfo w to a gain 6")
        self.ok("lfo w to a gain 3")
        self.assertEqual(self.lfo("w")["routes"], [{"target": "a gain", "amount": 3}])
        self.ok("lfo w to a gain +=1")
        self.assertEqual(self.lfo("w")["routes"][0]["amount"], 4)

    def test_route_to_fx_params(self):
        self.ok("lfo add w ; track a fx add filter ; master fx add comp")
        self.ok("lfo w to a filter cutoff 1500")
        self.ok("lfo w to a fx filter cutoff 100")  # `fx` may be there
        self.ok("lfo w to master comp threshold -6")
        targets = {r["target"]: r["amount"] for r in self.lfo("w")["routes"]}
        self.assertEqual(targets, {"a filter cutoff": 100, "master comp threshold": -6})

    def test_route_to_a_second_effect_of_the_same_plugin_by_position(self):
        self.ok("lfo add w ; track a fx add filter ; track a fx add filter")
        self.ok("lfo w to a 2 cutoff 500")
        self.assertEqual(self.lfo("w")["routes"][0]["target"], "a 2 cutoff")

    def test_route_to_lfo_params(self):
        self.ok("lfo add w ; lfo add slow sine 4")
        self.ok("lfo slow to w rate 1")
        self.ok("lfo slow to w depth 0.5 ; lfo slow to w phase 90")
        targets = [r["target"] for r in self.lfo("slow")["routes"]]
        self.assertEqual(targets, ["w rate", "w depth", "w phase"])

    def test_route_needs_an_amount_and_says_the_unit(self):
        self.ok("lfo add w")
        text = self.err("lfo w to a gain")
        self.assertIn("missing amount for a gain", text)
        self.assertIn("dB", text)
        self.assertEqual(self.lfo("w")["routes"], [])

    def test_incomplete_target_lists_what_could_follow(self):
        self.ok("lfo add w ; track a fx add filter")
        text = self.err("lfo w to")
        for word in ["a", "b", "master", "w"]:
            self.assertIn(word, text.split())
        text = self.err("lfo w to a")
        for word in ["gain", "pan", "pitch", "filter"]:
            self.assertIn(word, text)
        text = self.err("lfo w to a filter")
        self.assertIn("cutoff", text)
        self.assertIn("20..20000 Hz", text)

    def test_bad_targets(self):
        self.ok("lfo add w")
        self.err("lfo w to nosuch gain 1")
        self.err("lfo w to a nosuch 1")
        self.err("lfo w to master pan 1")  # the master has no pan
        self.err("lfo w to a filter cutoff 1")  # no such effect there
        self.assertEqual(self.lfo("w")["routes"], [])

    def test_unmap(self):
        self.ok("lfo add w ; lfo w to a gain 6 ; lfo w to b gain 6 ; lfo w to a pan 1")
        self.assertEqual(self.ok("lfo w unmap a gain"), "w unmapped a gain\n")
        self.assertEqual([r["target"] for r in self.lfo("w")["routes"]], ["b gain", "a pan"])
        self.assertIn("is not routed to", self.err("lfo w unmap a gain"))
        self.assertEqual(self.ok("lfo w unmap all"), "w unmapped all\n")
        self.assertEqual(self.lfo("w")["routes"], [])
        self.err("lfo w unmap")

    def test_routes_go_with_their_target(self):
        self.ok("lfo add w ; track a fx add filter")
        self.ok("lfo w to a gain 6 ; lfo w to b gain 6 ; lfo w to a filter cutoff 100")
        self.ok("track a fx rm filter")
        self.assertEqual([r["target"] for r in self.lfo("w")["routes"]], ["a gain", "b gain"])
        self.ok("track rm a")
        self.assertEqual([r["target"] for r in self.lfo("w")["routes"]], ["b gain"])

    def test_routes_to_a_removed_lfo_go(self):
        self.ok("lfo add w ; lfo add v ; lfo v to w rate 1 ; lfo v to a gain 1")
        self.ok("lfo rm w")
        self.assertEqual([r["target"] for r in self.lfo("v")["routes"]], ["a gain"])

    def test_status_shows_routes(self):
        self.ok("lfo add w ; lfo w to a gain 6")
        self.assertIn("-> a gain 6", self.ok("status"))


class LfoSound(TbTest):
    """A constant sample (0.25 at full velocity) played for the whole bar, modulated by a square LFO
    (+1 in the first half of a cycle, -1 in the second), so levels are easy to read."""

    def setUp(self):
        super().setUp()
        write_wav(os.path.join(self.work, "dc.wav"), [DC] * (2 * BAR + 100))
        self.ok("track add p dc.wav X" + "." * 15)
        self.ok("lfo add w square 1")  # one bar per cycle

    def at(self, w, frame, n=2000, ch="L"):
        return w.mean(frame - n // 2, frame + n // 2, ch)

    def halves(self, w):
        return self.at(w, BAR / 4), self.at(w, 3 * BAR / 4)

    def test_without_routes_nothing_changes(self):
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC, places=3)
        self.assertAlmostEqual(second, DC, places=3)

    def test_gain_route(self):
        self.ok("lfo w to p gain -6")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-6 / 20), places=3)  # +1 * -6 dB
        self.assertAlmostEqual(second, DC * 10 ** (6 / 20), places=3)  # -1 * -6 dB

    def test_amount_is_added_to_the_set_value(self):
        self.ok("track p gain -6 ; lfo w to p gain -6")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-12 / 20), places=3)
        self.assertAlmostEqual(second, DC, places=3)

    def test_depth_scales_the_amount(self):
        self.ok("lfo w to p gain -6 ; lfo w depth 0.5")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-3 / 20), places=3)
        self.assertAlmostEqual(second, DC * 10 ** (3 / 20), places=3)
        self.ok("lfo w depth 0")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC, places=3)
        self.assertAlmostEqual(second, DC, places=3)

    def test_phase_shifts_the_cycle(self):
        self.ok("lfo w to p gain -6 ; lfo w phase 180")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (6 / 20), places=3)
        self.assertAlmostEqual(second, DC * 10 ** (-6 / 20), places=3)

    def test_unipolar_output_is_0_to_1(self):
        self.ok("lfo w to p gain -6 ; lfo w polarity uni")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-6 / 20), places=3)  # 1 * -6 dB
        self.assertAlmostEqual(second, DC, places=3)  # 0

    def test_synced_rate_is_beats_per_cycle(self):
        # 1/2 = two beats per cycle: + for beat 1, - for beat 2, + for beat 3, - for beat 4
        self.ok("lfo w rate 1/2 ; lfo w to p gain -6")
        w = self.render()[0]
        lo, hi = DC * 10 ** (-6 / 20), DC * 10 ** (6 / 20)
        got = [self.at(w, BEAT * (i + 0.5)) for i in range(4)]
        for g, want in zip(got, [lo, hi, lo, hi]):
            self.assertAlmostEqual(g, want, places=3)

    def test_rate_follows_the_tempo(self):
        self.ok("tempo 60 ; lfo w rate 1/2 ; lfo w to p gain -6")
        beat = 2 * BEAT  # 60 bpm
        w = self.render(1)[0]
        lo, hi = DC * 10 ** (-6 / 20), DC * 10 ** (6 / 20)
        for i, want in enumerate([lo, hi, lo, hi]):
            self.assertAlmostEqual(self.at(w, beat * (i + 0.5)), want, places=3)

    def test_dotted_and_triplet_rates(self):
        # 1/4d = 1.5 beats per cycle: + for 0.75 beats, then - for 0.75
        self.ok("lfo w rate 1/4d ; lfo w to p gain -6")
        w = self.render()[0]
        lo, hi = DC * 10 ** (-6 / 20), DC * 10 ** (6 / 20)
        self.assertAlmostEqual(self.at(w, 0.375 * BEAT, 4000), lo, places=3)
        self.assertAlmostEqual(self.at(w, 1.125 * BEAT, 4000), hi, places=3)

    def test_two_lfos_add_up(self):
        self.ok("lfo add v square 1 ; lfo w to p gain -6 ; lfo v to p gain -6")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-12 / 20), places=3)
        self.assertAlmostEqual(second, DC * 10 ** (12 / 20), places=3)

    def test_pan_route(self):
        self.ok("lfo w to p pan 1")
        w = self.render()[0]
        self.assertEqual(self.at(w, BAR / 4, ch="L"), 0)  # +1: right only
        self.assertGreater(self.at(w, BAR / 4, ch="R"), 0.2)
        self.assertEqual(self.at(w, 3 * BAR / 4, ch="R"), 0)
        self.assertGreater(self.at(w, 3 * BAR / 4, ch="L"), 0.2)

    def test_master_gain_route(self):
        self.ok("lfo w to master gain -6")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-6 / 20), places=3)
        self.assertAlmostEqual(second, DC * 10 ** (6 / 20), places=3)

    def test_effect_param_route(self):
        self.ok("track p fx add gain")
        self.ok("lfo w to p gain gain -12")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC * 10 ** (-12 / 20), places=2)
        self.assertAlmostEqual(second, DC * 10 ** (12 / 20), places=2)

    def test_effect_param_is_clamped_to_its_range(self):
        # gain plugin: -60..24 dB; the set value 20 plus +12 stays at 24
        self.ok("track p fx add gain gain=20 ; lfo w to p gain gain 12")
        w = self.render()[0]
        self.assertLessEqual(self.at(w, 3 * BAR / 4), DC * 10 ** (24 / 20) * 1.01)

    def test_lfo_modulating_an_lfo_rate(self):
        # w runs at 1 cycle per bar; slow (one cycle per 4 bars, unipolar) speeds it up by up to 1 octave
        self.ok("lfo add slow saw 4 ; lfo slow polarity uni ; lfo slow to w rate 1")
        self.ok("lfo w to p gain -6")
        w = self.render()[0]
        self.assertTrue(w.peak() > 0)  # it runs without trouble; the route exists
        self.assertEqual(self.lfo("slow")["routes"][0]["target"], "w rate")

    def test_removed_route_is_silent_again(self):
        self.ok("lfo w to p gain -6")
        self.ok("lfo w unmap p gain")
        first, second = self.halves(self.render()[0])
        self.assertAlmostEqual(first, DC, places=3)
        self.assertAlmostEqual(second, DC, places=3)

    def test_sine_goes_smoothly_between_the_extremes(self):
        self.ok("lfo w shape sine ; lfo w to p gain -12")
        w = self.render()[0]
        # sine: 0 at the start, +1 at a quarter bar (-12 dB), 0 at half, -1 at 3/4 (+12 dB)
        self.assertAlmostEqual(self.at(w, BAR / 4, 600), DC * 10 ** (-12 / 20), delta=0.004)
        self.assertAlmostEqual(self.at(w, BAR / 2, 600), DC, delta=0.01)
        self.assertAlmostEqual(self.at(w, 3 * BAR / 4, 600), DC * 10 ** (12 / 20), delta=0.03)

    def test_a_muted_modulated_track_stays_silent(self):
        self.ok("lfo w to p gain -6 ; track p mute")
        self.assertEqual(self.render()[0].peak(), 0)


class Sidechain(TbTest):
    """macro: track <src> sidechain <dst> [db] [length] - each hit of src ducks dst."""

    def setUp(self):
        super().setUp()
        self.click("k_click.wav", 400, 0.5)
        write_wav(os.path.join(self.work, "dc.wav"), [DC] * (2 * BAR + 100))
        self.ok("track add kick k_click.wav X" + "." * 15)
        self.ok("track add pad dc.wav X" + "." * 15)

    def at(self, w, frame, n=400):
        return w.mean(frame, frame + n, "L")

    def test_ducks_and_recovers(self):
        self.ok("track kick sidechain pad -10 1/8")  # 1/8 = 12000 frames at 120 bpm
        w = self.render()[0]
        ducked = self.at(w, 1000)  # just after the hit: nearly the full -10 dB
        self.assertLess(ducked, DC * 10 ** (-8 / 20))
        self.assertGreater(ducked, DC * 10 ** (-10 / 20) * 0.98)
        mid = self.at(w, 6000)  # half way back (the duck is linear in dB)
        self.assertGreater(mid, ducked * 1.3)
        self.assertLess(mid, DC)
        self.assertAlmostEqual(self.at(w, 14000), DC, delta=0.002)  # recovered
        self.assertAlmostEqual(self.at(w, 60000), DC, delta=0.002)  # and stays there

    def test_defaults_are_10_db_over_an_eighth(self):
        self.ok("track kick sidechain pad")
        w = self.render()[0]
        self.assertLess(self.at(w, 1000), DC * 10 ** (-8 / 20))
        self.assertAlmostEqual(self.at(w, 14000), DC, delta=0.002)

    def test_every_hit_ducks_again(self):
        self.ok("loop 2")
        self.ok("track pad pattern X" + "." * 31)  # one long note, the kick hits once per bar
        self.ok("track kick sidechain pad -10 1/8")
        w = self.render()[0]
        self.assertLess(self.at(w, BAR + 1000), DC * 10 ** (-8 / 20))
        self.assertAlmostEqual(self.at(w, BAR + 20000), DC, delta=0.002)

    def test_a_muted_source_still_triggers(self):
        self.ok("track kick sidechain pad -10 1/8 ; track kick mute")
        w = self.render()[0]
        self.assertLess(self.at(w, 1000), DC * 10 ** (-8 / 20))

    def test_amount_is_in_db(self):
        self.ok("track kick sidechain pad -20 1/8")
        self.assertLess(self.at(self.render()[0], 500), DC * 10 ** (-18 / 20))

    def test_the_macro_builds_a_trigger_oneshot_lfo(self):
        self.ok("track kick sidechain pad -10 1/8")
        l = self.lfo("sc_kick_pad")
        self.assertEqual((l["shape"], l["rate"], l["trigger"], l["oneshot"], l["polarity"]),
                         ("sawdown", "1/8", "kick", True, "uni"))
        self.assertEqual(l["routes"], [{"target": "pad gain", "amount": -10}])

    def test_again_replaces_it(self):
        self.ok("track kick sidechain pad -10 1/8")
        self.ok("track kick sidechain pad -6 1/4")
        self.assertEqual(len(self.status()["lfos"]), 1)
        self.assertEqual(self.lfo("sc_kick_pad")["routes"][0]["amount"], -6)

    def test_off_removes_it(self):
        self.ok("track kick sidechain pad -10 1/8")
        self.ok("track kick sidechain pad off")
        self.assertEqual(self.status()["lfos"], [])
        self.assertAlmostEqual(self.at(self.render()[0], 1000), DC, delta=0.002)

    def test_off_without_a_sidechain_is_an_error(self):
        self.err("track kick sidechain pad off")

    def test_unknown_tracks(self):
        self.assertIn("no track 'nope'", self.err("track kick sidechain nope"))
        self.assertIn("no track 'nope'", self.err("track nope sidechain pad"))
        self.assertEqual(self.status()["lfos"], [])

    def test_one_undo_step(self):
        self.ok("track kick sidechain pad")
        self.ok("undo")
        self.assertEqual(self.status()["lfos"], [])

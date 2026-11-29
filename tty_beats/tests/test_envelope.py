"""Sample envelope: attack, decay, sustain and release of every hit of a sample track.

A hit of the constant 0.4 sample (24000 frames = 500 ms) at velocity x (0.75) sounds at 0.3;
the envelope scales that. Times are checked in renders at 120 bpm.
"""
import os

from tbtest import TbTest, SR, write_wav

LEVEL = 0.4 * 0.75


def ms(t):
    return int(SR * t / 1000)


class Envelope(TbTest):
    def setUp(self):
        super().setUp()
        write_wav(os.path.join(self.work, "const.wav"), [0.4] * ms(500))
        self.ok("track add k const.wav x...............")

    def mean(self, w, a, b):
        return w.mean(ms(a), ms(b))

    def test_off_by_default(self):
        w = self.render()[0]
        self.assertAlmostEqual(self.mean(w, 50, 450), LEVEL, places=2)
        e = self.track("k")["envelope"]
        self.assertEqual((e["attack"], e["decay"], e["sustain"], e["release"]), (0, 0, 1, 0))

    def test_attack_ramps_up(self):
        self.assertEqual(self.ok("track k attack 100"), "k attack 100 ms\n")
        w = self.render()[0]
        self.assertAlmostEqual(self.mean(w, 24, 26), LEVEL * 0.25, places=2)
        self.assertAlmostEqual(self.mean(w, 200, 300), LEVEL, places=2)

    def test_decay_falls_to_the_sustain_level(self):
        self.ok("track k decay 100 ; track k sustain 0.5")
        w = self.render()[0]
        self.assertAlmostEqual(self.mean(w, 49, 51), LEVEL * 0.75, places=2)
        self.assertAlmostEqual(self.mean(w, 200, 300), LEVEL * 0.5, places=2)

    def test_release_fades_the_end_of_the_sample(self):
        self.ok("track k release 100")
        w = self.render()[0]
        self.assertAlmostEqual(self.mean(w, 300, 390), LEVEL, places=2)
        self.assertAlmostEqual(self.mean(w, 449, 451), LEVEL * 0.5, places=2)

    def test_tension_bends_a_stage(self):
        self.assertEqual(self.ok("track k attack 100 ; track k tension attack 1"), "k attack 100 ms\nk attack tension 1\n")
        w = self.render()[0]
        # positive: slow at first, below the straight line (0.5 at 50 ms)
        self.assertLess(self.mean(w, 49, 51), LEVEL * 0.2)
        self.assertAlmostEqual(self.mean(w, 200, 300), LEVEL, places=2)
        self.ok("track k tension attack -1")
        self.assertGreater(self.mean(self.render()[0], 49, 51), LEVEL * 0.8)  # negative: fast at first

    def test_tension_bends_decay_and_release(self):
        self.ok("track k decay 100 ; track k sustain 0 ; track k tension decay -1")
        self.assertLess(self.mean(self.render()[0], 49, 51), LEVEL * 0.2)  # drops fast, then flattens
        self.ok("track k decay 0 ; track k sustain 1 ; track k release 100 ; track k tension release 1")
        self.assertGreater(self.mean(self.render()[0], 449, 451), LEVEL * 0.8)  # holds, then drops late

    def test_tension_range_and_stage(self):
        self.err("track k tension attack 1.5")
        self.err("track k tension sustain 0.5")
        self.err("track k tension")

    def test_bypass_plays_the_sample_as_it_is_and_keeps_the_values(self):
        self.ok("track k attack 100 ; track k release 100")
        self.assertEqual(self.ok("track k envelope bypass on"), "k envelope bypassed\n")
        w = self.render()[0]
        self.assertAlmostEqual(self.mean(w, 24, 26), LEVEL, places=2)
        e = self.track("k")["envelope"]
        self.assertEqual((e["attack"], e["release"], e["bypass"]), (100, 100, True))
        self.ok("save b.tb")
        self.ok("track k envelope bypass off")
        self.assertLess(self.mean(self.render()[0], 24, 26), LEVEL * 0.3)
        self.ok("load b.tb")
        self.assertTrue(self.track("k")["envelope"]["bypass"])

    def test_bypass_usage_and_track_kind(self):
        self.err("track k envelope")
        self.err("track k envelope bypass maybe")
        self.ok("track add s synth poly")
        self.err("track s envelope bypass on")

    def test_it_applies_to_every_voice_of_the_track(self):
        self.ok("track k pattern x.x............. ; track k attack 100")
        w = self.render()[0]
        self.assertAlmostEqual(w.mean(12000 + ms(24), 12000 + ms(26)), LEVEL * 1.25, places=2)  # + the first hit, which started 250 ms ago and is at full level

    def test_ranges_and_track_kinds(self):
        self.err("track k attack -1")
        self.err("track k release 20000")
        self.err("track k sustain 1.5")
        self.ok("track add s synth poly")
        self.err("track s attack 10")

    def test_save_and_load_keep_it(self):
        self.ok("track k attack 5 ; track k decay 200 ; track k sustain 0.4 ; track k release 80")
        self.ok("track k tension attack 0.3 ; track k tension decay -0.5 ; track k tension release 1")
        self.ok("save e.tb")
        self.ok("track k attack 0 ; track k decay 0 ; track k sustain 1 ; track k release 0")
        self.ok("track k tension attack 0 ; track k tension decay 0 ; track k tension release 0")
        self.ok("load e.tb")
        e = self.track("k")["envelope"]
        self.assertEqual((e["attack"], e["decay"], e["sustain"], e["release"]), (5, 200, 0.4, 80))
        self.assertEqual((e["attack_tension"], e["decay_tension"], e["release_tension"]), (0.3, -0.5, 1))

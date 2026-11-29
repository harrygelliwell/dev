"""The voice filter of sample tracks and their modulatable envelope. Renders at 120 bpm (a 16th = 6000 frames)."""
from tbtest import TbTest, SR, step_frames, write_wav

STEP = int(step_frames())


class VoiceFilterCommands(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.ok("track add k click.wav x...............")

    def vcf(self):
        return self.track("k")["vcf"]

    def test_off_by_default(self):
        v = self.vcf()
        self.assertEqual((v["type"], v["cutoff"], v["res"], v["amount"]), ("off", 2000, 0.1, 0))
        self.assertEqual(v["envelope"]["sustain"], 1)
        self.assertEqual(self.ok("track k vcf"), "k vcf  off  cutoff 2000 Hz  res 0.1  amount 0 oct  env attack 0 decay 0 sustain 1 release 0\n")

    def test_settings(self):
        self.assertEqual(self.ok("track k vcf type lp"), "k vcf type lp\n")
        self.assertEqual(self.ok("track k vcf cutoff 800"), "k vcf cutoff 800 Hz\n")
        self.assertEqual(self.ok("track k vcf res 0.5"), "k vcf res 0.5\n")
        self.assertEqual(self.ok("track k vcf amount -2"), "k vcf amount -2 oct\n")
        self.assertEqual(self.ok("track k vcf attack 10"), "k vcf attack 10 ms\n")
        self.assertEqual(self.ok("track k vcf decay 200"), "k vcf decay 200 ms\n")
        self.assertEqual(self.ok("track k vcf sustain 0.25"), "k vcf sustain 0.25\n")
        self.assertEqual(self.ok("track k vcf release 50"), "k vcf release 50 ms\n")
        self.assertEqual(self.ok("track k vcf tension decay 0.5"), "k vcf decay tension 0.5\n")
        self.assertEqual(self.ok("track k vcf envelope bypass"), "k vcf envelope bypassed\n")
        v = self.vcf()
        self.assertEqual((v["type"], v["cutoff"], v["res"], v["amount"]), ("lp", 800, 0.5, -2))
        e = v["envelope"]
        self.assertEqual((e["attack"], e["decay"], e["sustain"], e["release"], e["decay_tension"], e["bypass"]), (10, 200, 0.25, 50, 0.5, True))
        self.assertIn("lp", self.ok("status"))

    def test_the_amplitude_envelope_is_unchanged(self):
        self.ok("track k vcf attack 10 ; track k attack 5")
        self.assertEqual((self.track("k")["envelope"]["attack"], self.vcf()["envelope"]["attack"]), (5, 10))

    def test_relative_values(self):
        self.ok("track k vcf cutoff 1000 ; track k vcf cutoff +=500")
        self.assertEqual(self.vcf()["cutoff"], 1500)

    def test_errors(self):
        self.assertIn("off lp hp bp", self.err("track k vcf type notch"))
        self.assertIn("out of range", self.err("track k vcf cutoff 10"))
        self.assertIn("out of range", self.err("track k vcf cutoff 30000"))
        self.assertIn("out of range", self.err("track k vcf res 2"))
        self.assertIn("out of range", self.err("track k vcf amount 9"))
        self.assertIn("unknown vcf property", self.err("track k vcf wobble 1"))
        self.assertIn("missing", self.err("track k vcf cutoff"))
        self.assertEqual(self.vcf()["type"], "off")

    def test_only_sample_tracks_have_it(self):
        self.ok("track add s synth poly")
        self.assertIn("sample tracks", self.err("track s vcf type lp"))
        self.assertIn("sample tracks", self.err("track s attack 5"))
        self.assertNotIn("s vcf", self.ok("status"))
        self.assertIn("bad target", self.err("auto s vcf cutoff set 1 100"))
        self.assertIn("bad target", self.err("auto s attack set 1 100"))

    def test_save_load_and_undo(self):
        self.ok("track k vcf type bp ; track k vcf cutoff 700 ; track k vcf res 0.4 ; track k vcf amount 2.5")
        self.ok("track k vcf attack 5 ; track k vcf decay 90 ; track k vcf sustain 0.3 ; track k vcf release 40")
        self.ok("track k vcf tension attack -0.5 ; track k vcf tension release 0.25 ; track k vcf envelope bypass on")
        before = self.vcf()
        self.ok("save v.tb ; track k vcf type off ; track k vcf cutoff 300 ; load v.tb")
        self.assertEqual(self.vcf(), before)
        self.ok("track k vcf cutoff 100")
        self.ok("undo")
        self.assertEqual(self.vcf(), before)

    def test_the_params_are_targets_everywhere(self):
        self.ok("lfo add w")
        for p in ["attack", "decay", "sustain", "release", "vcf cutoff", "vcf res", "vcf amount", "vcf attack", "vcf decay", "vcf sustain", "vcf release"]:
            self.ok(f"lfo w to k {p} 0.1")
            self.ok(f"track k step 1 {p} 0.2")
            self.ok(f"track k ghost {p} 0.1")
            self.ok(f"auto k {p} set 1 0.5")
        self.assertEqual(len(self.lfo("w")["routes"]), 11)
        self.assertEqual(self.lfo("w")["routes"][4]["target"], "k vcf cutoff")
        self.assertIn("incomplete target", self.err("lfo w to k vcf"))


class VoiceFilterSound(TbTest):
    """A long steady tone, one hit: the level shows how much the filter lets through."""

    def setUp(self):
        super().setUp()
        self.tone("hi.wav", 6000, n=30000)
        self.tone("lo.wav", 200, n=30000)
        self.ok("track add hi hi.wav x............... ; track add lo lo.wav x...............")
        self.ok("track lo mute")

    def level(self, a=3000, b=8000, track="hi"):
        other = "lo" if track == "hi" else "hi"
        self.ok(f"track {track} unmute ; track {other} mute")
        return self.render()[0].level(a, b)

    def test_off_passes_everything(self):
        self.assertAlmostEqual(self.level(), 0.5 * 0.75 * 0.6366, delta=0.03)  # a sine of 0.5: mean |x| = 2/pi * peak

    def test_low_pass_cuts_highs_and_keeps_lows(self):
        dry_hi, dry_lo = self.level(), self.level(track="lo")
        self.ok("track hi vcf type lp ; track hi vcf cutoff 500 ; track lo vcf type lp ; track lo vcf cutoff 2000")
        self.assertLess(self.level(), 0.1 * dry_hi)
        self.assertAlmostEqual(self.level(track="lo"), dry_lo, delta=0.1 * dry_lo)

    def test_high_pass_cuts_lows_and_keeps_highs(self):
        dry_hi, dry_lo = self.level(), self.level(track="lo")
        self.ok("track hi vcf type hp ; track hi vcf cutoff 2000 ; track lo vcf type hp ; track lo vcf cutoff 2000")
        self.assertAlmostEqual(self.level(), dry_hi, delta=0.2 * dry_hi)
        self.assertLess(self.level(track="lo"), 0.1 * dry_lo)

    def test_band_pass_keeps_the_band(self):
        dry_hi, dry_lo = self.level(), self.level(track="lo")
        self.ok("track hi vcf type bp ; track hi vcf cutoff 6000 ; track hi vcf res 0.5 ; track lo vcf type bp ; track lo vcf cutoff 6000 ; track lo vcf res 0.5")
        self.assertGreater(self.level(), 0.5 * dry_hi)
        self.assertLess(self.level(track="lo"), 0.15 * dry_lo)

    def test_resonance_boosts_the_cutoff(self):
        self.ok("track hi vcf type lp ; track hi vcf cutoff 6000 ; track hi vcf res 0")
        flat = self.level()
        self.ok("track hi vcf res 0.3")
        self.assertGreater(self.level(), 2 * flat)

    def test_the_envelope_opens_the_filter_and_closes_it_again(self):
        # 500 Hz closed, 3 octaves up (4 kHz) at the start, falling over 100 ms to nothing
        self.ok("track hi vcf type lp ; track hi vcf cutoff 500 ; track hi vcf amount 4 ; track hi vcf decay 100 ; track hi vcf sustain 0")
        early, late = self.level(0, 1500), self.level(20000, 25000)
        self.assertGreater(early, 5 * late)

    def test_bypassing_the_envelope_leaves_the_cutoff_alone(self):
        dry = self.level(0, 1500)
        self.ok("track hi vcf type lp ; track hi vcf cutoff 500 ; track hi vcf amount 4 ; track hi vcf decay 100 ; track hi vcf sustain 0")
        self.assertGreater(self.level(0, 1500), 0.5 * dry)  # opened by the envelope
        self.ok("track hi vcf envelope bypass on")
        self.assertLess(self.level(0, 1500), 0.1 * dry)

    def test_a_negative_amount_closes_the_filter(self):
        self.ok("track hi vcf type lp ; track hi vcf cutoff 8000 ; track hi vcf amount -4 ; track hi vcf decay 100 ; track hi vcf sustain 0")
        early, late = self.level(0, 1500), self.level(20000, 25000)
        self.assertLess(early, late / 5)

    def test_a_lock_sets_the_cutoff_for_one_hit(self):
        self.ok("track hi vcf type lp ; track hi vcf cutoff 500 ; track hi pattern x.x.............. ; track hi step 3 vcf cutoff 12000")
        w = self.render()[0]
        self.assertLess(w.level(3000, 8000), 0.1 * w.level(2 * STEP + 3000, 2 * STEP + 8000))

    def test_a_lock_sets_the_type_for_one_hit(self):
        self.ok("track hi vcf cutoff 500 ; track hi pattern x.x.............. ; track hi step 3 vcf type 1")  # step 3: lp
        w = self.render()[0]
        self.assertGreater(w.level(3000, 8000), 5 * w.level(2 * STEP + 3000, 2 * STEP + 8000))  # step 1 is off: unfiltered

    def test_an_lfo_modulates_the_cutoff(self):
        self.ok("track hi vcf type lp ; track hi vcf cutoff 500 ; lfo add w square 1 ; lfo w polarity uni ; lfo w to hi vcf cutoff 11000")
        open_ = self.level(3000, 5000)  # the first half of the cycle is 1
        self.ok("lfo w phase 180")
        self.assertGreater(open_, 5 * self.level(3000, 5000))

    def test_the_song_automation_opens_the_filter(self):
        self.ok("track hi vcf type lp ; track hi pattern x...............; song set p1 1 4 ; view song ; loop 1 4")
        self.ok("track hi pattern xxxxxxxxxxxxxxxx ; auto hi vcf cutoff set 1 300 ; auto hi vcf cutoff set 3 12000")
        w = self.render(4)[0]
        self.assertGreater(w.level(2 * 16 * STEP + 3000, 2 * 16 * STEP + 5000), 5 * w.level(3000, 5000))


class EnvelopeTargets(TbTest):
    def setUp(self):
        super().setUp()
        write_wav(self.work + "/long.wav", [0.5] * 20000)
        self.ok("track add k long.wav x.......x.......")

    def test_a_lock_sets_the_attack_of_one_hit(self):
        self.ok("track k step 9 attack 100")
        w = self.render()[0]
        self.assertGreater(w.level(300, 900), 0.2)  # step 1: no attack
        self.assertLess(w.level(8 * STEP + 300, 8 * STEP + 900), 0.05)  # step 9: 100 ms attack

    def test_an_lfo_modulates_the_sustain(self):
        self.ok("track k decay 1")  # (an envelope that is not neutral)
        self.assertGreater(self.render()[0].level(2000, 4000), 0.3)
        self.ok("lfo add w square 8 ; lfo w polarity uni ; lfo w to k sustain -1")  # 1 in the first half of 8 bars
        self.assertLess(self.render()[0].level(2000, 4000), 0.01)

    def test_a_ghost_lock_offsets_the_attack(self):
        self.ok("track k pattern x.......o.......")
        self.ok("track k ghost attack 100 ; track k ghost vel 0")
        w = self.render()[0]
        self.assertGreater(w.level(300, 900), 0.2)
        self.assertLess(w.level(8 * STEP + 300, 8 * STEP + 900), 0.05)

"""Presets: an effect's params saved under a name in plugins/<plugin>/presets/ and loaded again."""
import os

from tbtest import TbTest


class Presets(TbTest):
    def setUp(self):
        super().setUp()
        self.click("dc.wav", 6000, 0.5)
        self.ok("track add a dc.wav X" + "." * 15)
        self.ok("track a fx add delay time=1/8 feedback=60 mix=40")

    def params(self, i=0):
        return self.track("a")["fx"][i]["params"]

    def test_save_writes_the_params_into_the_plugins_folder(self):
        self.ok("track a fx delay preset save dub")
        path = os.path.join(self.root, "plugins", "delay", "presets", "dub.pre")
        with open(path) as f:
            text = f.read()
        self.assertIn("feedback=60", text)
        self.assertIn("time=1/8", text)  # a note value stays one

    def test_load_sets_all_params_back(self):
        self.ok("track a fx delay preset save dub")
        self.ok("track a fx delay feedback 10 ; track a fx delay time 200 ; track a fx delay mix 5")
        self.ok("track a fx delay preset load dub")
        p = self.params()
        self.assertEqual((p["feedback"], p["mix"]), (60, 40))
        self.assertIn("1/8", self.ok("track a fx delay"))

    def test_load_resets_params_the_preset_does_not_have(self):
        os.makedirs(os.path.join(self.root, "plugins", "delay", "presets"))
        with open(os.path.join(self.root, "plugins", "delay", "presets", "small.pre"), "w") as f:
            f.write("mix=10\n")
        self.ok("track a fx delay preset load small")
        p = self.params()
        self.assertEqual((p["mix"], p.get("feedback", 35)), (10, 35))  # 35 = the default (not listed)

    def test_load_is_one_undo_step_and_keeps_bypass(self):
        self.ok("track a fx delay preset save dub")
        self.ok("track a fx delay feedback 10 ; track a fx delay bypass on")
        self.ok("track a fx delay preset load dub")
        self.assertEqual(self.params()["feedback"], 60)
        self.assertTrue(self.track("a")["fx"][0]["bypass"])
        self.ok("undo")
        self.assertEqual(self.params()["feedback"], 10)

    def test_list_shows_the_plugins_presets(self):
        self.assertIn("no presets", self.ok("track a fx delay preset"))
        self.ok("track a fx delay preset save b ; track a fx delay preset save a")
        self.assertEqual(self.ok("track a fx delay preset"), "a\nb\n")

    def test_save_is_no_undo_step(self):
        self.ok("track a fx delay feedback 20")
        self.ok("track a fx delay preset save dub")
        self.ok("undo")
        self.assertEqual(self.params()["feedback"], 60)

    def test_errors(self):
        self.assertIn("no preset 'nope'", self.err("track a fx delay preset load nope"))
        self.assertIn("bad preset name", self.err("track a fx delay preset save ../x"))
        self.assertIn("preset", self.err("track a fx delay preset save"))
        self.assertIn("save or load", self.err("track a fx delay preset kill x"))

    def test_the_hint_lists_the_presets(self):
        self.ok("track a fx delay preset save dub")
        self.assertIn("dub", self.err("track a fx delay preset load"))

    def test_a_preset_works_for_a_synth_instrument(self):
        self.ok("track add s synth poly")
        self.ok("track s fx 1 preset save lead")
        self.ok("track s fx 1 preset load lead")

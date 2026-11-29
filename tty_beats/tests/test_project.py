"""Projects (save/load), undo/redo."""
import glob
import json
import os
import re
import subprocess

from tbtest import TbTest, Tbd, ROOT, write_wav

NOISE = re.compile(r'"(peak_db|position|value|free_step)":[^,}\]]*')


def normal(status_json):
    """A project's state without what changes while it plays (meters, positions)."""
    return NOISE.sub("", status_json)


# Every feature that is saved: if it is not in the file, it is gone after a load.
RICH = r"""
tempo 97.5
loop 2
master gain -1.5
master fx add comp threshold=-10 ratio=2
master fx add delay time=1/8 mix=10
master fx delay bypass on
track add kick click.wav "X...x...X...x..."
track kick gain -3
track kick pan -0.25
track kick pitch 2
track kick choke 1
track kick nudge 0 10
track kick note c3
track kick fx add filter cutoff=900
track kick fx add filter mode=1 cutoff=300
track kick step 5 gain -4 {50%}
track kick step 9 1 cutoff 300
track kick step 13 2 cutoff 100
track add hat "my click.wav" "x... x.o.x[3].x~20{4}"
track hat mute
track add free pad tone.wav "x......."
track pad solo
track pad fx add delay time=1/4d
track add lead synth poly "x:c3,eb3(2)...x:g3(50%)"
track lead poly cutoff 800 reso=35
track lead fx add gain gain=-3
track add ext midi 3 "x:c2...x:g2(120ms)"
lfo add w sine 1/8t
lfo w depth 0.5
lfo w phase 45
lfo w reset on
lfo add sc sawdown 1/8
lfo sc trigger kick
lfo sc oneshot on
lfo sc polarity uni
lfo add slow tri 0.3hz
lfo w to kick gain 3
lfo w to kick 1 cutoff 500
lfo w to kick 2 cutoff 200
lfo w to master gain -1
lfo sc to hat pan 0.5
lfo slow to w rate 1
"""


class ProjectTest(TbTest):
    def setUp(self):
        super().setUp()
        self.click()
        self.click("my click.wav", 300, 0.3)
        self.tone("tone.wav", 220, 3000, 0.4)

    def rich(self):
        self.ok(RICH)

    def saved(self, name="p.tb"):
        with open(os.path.join(self.work, name)) as f:
            return f.read()


class SaveLoad(ProjectTest):
    def test_the_file_is_a_script_of_commands(self):
        self.rich()
        self.assertEqual(self.ok("save p.tb"), f"saved {self.work}/p.tb\n")
        text = self.saved()
        self.assertTrue(text.startswith("# tty_beats project\n"))
        for line in ["tempo 97.5", "loop 2", "master gain -1.5", "track add kick ", "lfo add w sine 1/8t"]:
            self.assertIn(line, text)
        # a script: loading it into a fresh daemon through `tb -` gives the same project
        words = {l.split()[0] for l in text.splitlines() if l.strip() and not l.startswith("#")}
        self.assertTrue(words <= {"tempo", "loop", "master", "track", "lfo"}, words)

    def test_save_load_roundtrip_keeps_everything(self):
        self.rich()
        before = normal(self.ok("status json"))
        self.ok("save p.tb")
        self.ok("load p.tb")
        self.assertEqual(normal(self.ok("status json")), before)

    def test_save_load_in_a_fresh_daemon(self):
        self.rich()
        before = normal(self.ok("status json"))
        self.ok("save p.tb")
        d2 = self.second_daemon()
        self.assertTrue(d2.request("load p.tb")[0])
        self.assertEqual(normal(d2.request("status json")[1]), before)

    def second_daemon(self):
        import shutil
        import tempfile
        from tbtest import short_tmp
        tmp = tempfile.mkdtemp(prefix="tb", dir=short_tmp())
        self.addCleanup(shutil.rmtree, tmp, True)
        d2 = Tbd(tmp)
        self.addCleanup(d2.stop)
        d2.start()
        d2.work = self.work  # the project and its samples are here
        return d2

    def test_the_sound_is_the_same_after_a_roundtrip(self):
        self.rich()
        self.ok("track kick unmute ; track hat unmute ; track pad unsolo")
        self.ok("render a.wav 2")
        self.ok("save p.tb ; load p.tb")
        self.ok("render b.wav 2")
        with open(os.path.join(self.work, "a.wav"), "rb") as fa, open(os.path.join(self.work, "b.wav"), "rb") as fb:
            self.assertEqual(fa.read(), fb.read())

    def test_saving_a_loaded_project_gives_the_same_file(self):
        self.rich()
        self.ok("save one.tb ; load one.tb ; save two.tb")
        self.assertEqual(self.saved("one.tb"), self.saved("two.tb"))

    def test_load_replaces_the_whole_project(self):
        self.ok("tempo 80 ; loop 3 ; track add old click.wav ; lfo add oldlfo ; master gain -9 ; master fx add comp")
        self.ok("track add a click.wav x...")
        self.ok("save small.tb")
        self.ok("track add b click.wav ; lfo add other ; tempo 150 ; master fx add delay")
        self.ok("load small.tb")
        s = self.status()
        self.assertEqual([t["name"] for t in s["tracks"]], ["old", "a"])
        self.assertEqual([l["name"] for l in s["lfos"]], ["oldlfo"])
        self.assertEqual((s["bpm"], s["loop_bars"], s["master"]["gain_db"]), (80, 3, -9))
        self.assertEqual([f["plugin"] for f in s["master"]["fx"]], ["comp"])

    def test_load_an_empty_project_clears_everything(self):
        self.ok("track add a click.wav ; lfo add w ; tempo 150")
        with open(os.path.join(self.work, "empty.tb"), "w") as f:
            f.write("# nothing\n")
        self.ok("load empty.tb")
        s = self.status()
        self.assertEqual((s["tracks"], s["lfos"], s["bpm"], s["loop_bars"]), ([], [], 120, 1))

    def test_load_reply(self):
        self.ok("track add a click.wav ; track add b click.wav ; save p.tb")
        self.assertEqual(self.ok("load p.tb"), f"loaded {self.work}/p.tb (2 tracks)\n")

    def test_load_keeps_playing(self):
        self.ok("track add a click.wav x... ; save p.tb ; play")
        self.ok("load p.tb")
        self.assertTrue(self.status()["playing"])

    def test_load_while_playing_plays_the_new_project(self):
        self.ok("track add a click.wav X...............")
        self.ok("save p.tb")
        self.ok("track rm a ; play")
        self.ok("load p.tb")
        self.ok("render r.wav 1")
        self.assertTrue(self.status()["playing"])
        self.assertEqual(len(self.status()["tracks"]), 1)

    def test_load_can_be_undone(self):
        self.ok("track add a click.wav ; save p.tb ; tempo 100 ; track add b click.wav")
        self.ok("load p.tb")
        self.assertEqual(len(self.status()["tracks"]), 1)
        self.ok("undo")
        s = self.status()
        self.assertEqual((len(s["tracks"]), s["bpm"]), (2, 100))
        self.ok("redo")
        self.assertEqual(len(self.status()["tracks"]), 1)

    def test_load_errors_change_nothing(self):
        self.ok("track add a click.wav ; tempo 99")
        before = normal(self.ok("status json"))
        self.assertIn("cannot read", self.err("load nothere.tb"))
        with open(os.path.join(self.work, "bad.tb"), "w") as f:
            f.write("tempo 140\ntrack add b click.wav\nfrobnicate now\n")
        self.assertIn("unknown command 'frobnicate'", self.err("load bad.tb"))
        with open(os.path.join(self.work, "nosample.tb"), "w") as f:
            f.write("tempo 140\ntrack add b missing.wav\n")
        self.assertIn("sample not found: missing.wav", self.err("load nosample.tb"))
        self.assertEqual(normal(self.ok("status json")), before)
        self.err("load")

    def test_load_without_a_name_lists_the_projects(self):
        self.project("alpha.tb", "tempo 101\n")
        self.project("beta.tb", "tempo 102\n")
        text = self.err("load")
        self.assertIn("projects/alpha.tb", text)
        self.assertIn("projects/beta.tb", text)

    def test_a_project_with_a_removed_param_loads_with_a_warning(self):
        with open(os.path.join(self.work, "old.tb"), "w") as f:
            f.write("track add a click.wav\ntrack a fx add comp ratio=6 oldparam=3 knee=2\n")
        text = self.ok("load old.tb")
        self.assertIn("loaded", text)
        self.assertIn("warning: comp: param 'oldparam' no longer exists, skipped", text)
        p = self.track("a")["fx"][0]["params"]
        self.assertEqual((p["ratio"], p["knee"]), (6, 2))

    def test_comments_and_blank_lines_in_a_project(self):
        with open(os.path.join(self.work, "c.tb"), "w") as f:
            f.write("# my song\n\ntempo 111   # fast\n\n   # indented\nloop 2\n")
        self.ok("load c.tb")
        self.assertEqual((self.status()["bpm"], self.status()["loop_bars"]), (111, 2))

    def test_macros_in_projects_are_expanded(self):
        with open(os.path.join(self.work, "m.tb"), "w") as f:
            f.write("track add kick click.wav x...\ntrack add pad click.wav x...\ntrack kick sidechain pad -8 1/8\n")
        self.ok("load m.tb")
        self.ok("save m2.tb")
        self.assertIn("lfo add sc_kick_pad sawdown 1/8", self.saved("m2.tb"))
        self.assertIn("lfo sc_kick_pad to pad gain -8", self.saved("m2.tb"))
        self.ok("load m2.tb")
        self.assertEqual(self.lfo("sc_kick_pad")["routes"][0]["amount"], -8)


class WhereProjectsLive(ProjectTest):
    """`<project>` in `load` / `save`: the hints list projects/<name>.tb of the project root, so
    that is what must work, from wherever the command comes from."""

    def setUp(self):
        super().setUp()
        self.project("song.tb", "tempo 133\nloop 2\n")
        self.elsewhere = os.path.join(self.tmp, "elsewhere")
        os.mkdir(self.elsewhere)

    def load_from(self, cwd, name):
        return self.d.request("load", name, cwd=cwd)

    def test_absolute_path(self):
        ok, text = self.load_from(self.elsewhere, f"{self.root}/projects/song.tb")
        self.assertTrue(ok, text)
        self.assertEqual(self.status()["bpm"], 133)

    def test_relative_to_the_working_directory(self):
        with open(os.path.join(self.elsewhere, "here.tb"), "w") as f:
            f.write("tempo 77\n")
        ok, text = self.load_from(self.elsewhere, "here.tb")
        self.assertTrue(ok, text)
        self.assertEqual(self.status()["bpm"], 77)

    def test_the_names_listed_by_the_hint_load_from_any_directory(self):
        listed = re.findall(r"projects/\S+\.tb", self.err("load"))
        self.assertEqual(listed, ["projects/song.tb"])
        ok, text = self.load_from(self.elsewhere, listed[0])
        self.assertTrue(ok, text)
        self.assertEqual(self.status()["bpm"], 133)

    def test_the_name_without_directory_and_extension(self):
        for name in ["song", "song.tb"]:
            self.ok("tempo 100")
            ok, text = self.load_from(self.elsewhere, name)
            self.assertTrue(ok, f"load {name}: {text}")
            self.assertEqual(self.status()["bpm"], 133, name)

    def test_a_file_in_the_working_directory_wins_over_a_project_of_the_same_name(self):
        with open(os.path.join(self.elsewhere, "song.tb"), "w") as f:
            f.write("tempo 55\n")
        self.load_from(self.elsewhere, "song.tb")
        self.assertEqual(self.status()["bpm"], 55)

    def test_a_bare_name_saved_is_loaded_by_the_same_name(self):
        self.ok("track add a click.wav x... ; tempo 91")
        self.ok("save mysong")
        self.ok("tempo 100 ; track rm a")
        self.ok("load mysong")
        self.assertEqual((self.status()["bpm"], len(self.status()["tracks"])), (91, 1))

    def test_a_directory_is_not_a_project(self):
        self.ok("track add a click.wav x...")
        self.assertIn("cannot read", self.err("load projects"))
        self.assertIn("cannot read", self.err(f"load {self.root}/projects"))
        self.assertEqual(len(self.status()["tracks"]), 1)

    def test_save_with_a_path_goes_where_it_says(self):
        self.ok("tempo 91")
        ok, text = self.d.request("save", "sub.tb", cwd=self.elsewhere)
        self.assertTrue(ok, text)
        self.assertTrue(os.path.exists(os.path.join(self.elsewhere, "sub.tb")))


class SaveRules(ProjectTest):
    def test_save_without_a_name_needs_one(self):
        self.assertIn("usage: save <file>", self.err("save"))

    def test_save_remembers_the_name(self):
        self.ok("tempo 91 ; save p.tb")
        self.ok("tempo 92")
        self.assertEqual(self.ok("save"), f"saved {self.work}/p.tb\n")
        self.assertIn("tempo 92", self.saved())

    def test_load_sets_the_name_for_save(self):
        self.ok("tempo 91 ; save p.tb")
        self.ok("tempo 100 ; load p.tb")
        self.ok("tempo 95 ; save")
        self.assertIn("tempo 95", self.saved())

    def test_save_to_an_unwritable_place(self):
        self.assertIn("cannot write", self.err("save /nonexistent/dir/p.tb"))

    def test_names_with_spaces(self):
        self.ok("track add a click.wav x... ; save 'my song.tb'")
        self.assertTrue(os.path.exists(os.path.join(self.work, "my song.tb")))
        self.ok("track rm a")
        self.ok("load 'my song.tb'")
        self.assertEqual(len(self.status()["tracks"]), 1)

    def test_samples_with_spaces_survive(self):
        self.ok("track add a 'my click.wav' x...")
        self.ok("save p.tb ; load p.tb")
        self.assertTrue(self.track("a")["sample"].endswith("my click.wav"))

    def test_patterns_with_layout_survive(self):
        self.ok("track add a click.wav 'x... | x.x. X'")
        before = self.track("a")["pattern"]
        self.ok("save p.tb ; load p.tb")
        self.assertEqual(self.track("a")["pattern"].replace(" ", ""), before.replace(" ", ""))

    def test_empty_names_and_edge_values_survive(self):
        self.ok("track add empty ; track add free f click.wav x. ; track add s synth poly ; track add m midi 16")
        self.ok("tempo 20.5 ; loop 64 ; master gain -96")
        before = normal(self.ok("status json"))
        self.ok("save p.tb ; load p.tb")
        self.assertEqual(normal(self.ok("status json")), before)

    def test_sync_params_survive_as_note_values(self):
        self.ok("track add a click.wav ; track a fx add delay time=1/8t ; track a fx add comp release=0.5hz")
        self.ok("save p.tb")
        self.assertIn("time=1/8t", self.saved())
        self.ok("tempo 60 ; load p.tb")
        self.assertAlmostEqual(self.track("a")["fx"][0]["params"]["time"], 500 / 3, places=2)  # at the project's 120 bpm

    def test_locks_and_conditions_survive(self):
        self.ok("track add a click.wav X... ; track a fx add filter")
        self.ok("track a step 1 gain -3 {4} ; track a step 5 filter cutoff 700 {25%} ; track a step 9 pan 0.5")
        before = self.track("a")["locks"]
        self.ok("save p.tb ; load p.tb")
        self.assertEqual(self.track("a")["locks"], before)
        self.assertEqual(len(before), 3)

    def test_two_effects_of_one_plugin_keep_their_own_locks_and_routes(self):
        self.ok("track add a click.wav X... ; track a fx add filter cutoff=500 ; track a fx add filter cutoff=900")
        self.ok("track a step 5 2 cutoff 100 ; lfo add w ; lfo w to a 1 cutoff 50 ; lfo w to a 2 cutoff 60")
        before = normal(self.ok("status json"))
        self.ok("save p.tb ; load p.tb")
        self.assertEqual(normal(self.ok("status json")), before)

    def test_bypass_mute_solo_survive(self):
        self.ok("track add a click.wav ; track add b click.wav ; track a mute ; track b solo")
        self.ok("track a fx add comp ; track a fx comp bypass ; master fx add comp ; master fx comp bypass")
        before = normal(self.ok("status json"))
        self.ok("save p.tb ; load p.tb")
        self.assertEqual(normal(self.ok("status json")), before)


class ShippedProjects(TbTest):
    """The projects in projects/ must keep loading."""

    def test_every_project_loads_cleanly_and_plays(self):
        files = sorted(glob.glob(os.path.join(ROOT, "projects", "*.tb")))
        self.assertTrue(files)
        for f in files:
            text = self.ok(f"load {f}")
            self.assertRegex(text, r"^loaded .* \(\d+ tracks\)\n$", f"{f}: {text}")  # no warnings
            before = normal(self.ok("status json"))
            self.ok(f"save {self.work}/again.tb")
            self.ok(f"load {self.work}/again.tb")
            self.assertEqual(normal(self.ok("status json")), before, f"{f} changes over a save/load")
            w, rep = self.render(2, name="shipped.wav")
            self.assertGreater(w.peak(), 0.01, f"{f} is silent")
            self.assertLess(w.peak(), 8, f)


class UndoRedo(TbTest):
    def setUp(self):
        super().setUp()
        self.click()

    def bpm(self):
        return self.status()["bpm"]

    def test_undo_and_redo(self):
        self.ok("tempo 100")
        self.ok("tempo 90")
        self.assertEqual(self.ok("undo"), "undo ok\n")
        self.assertEqual(self.bpm(), 100)
        self.ok("undo")
        self.assertEqual(self.bpm(), 120)
        self.assertEqual(self.ok("redo"), "redo ok\n")
        self.assertEqual(self.bpm(), 100)
        self.ok("redo")
        self.assertEqual(self.bpm(), 90)

    def test_nothing_to_undo_or_redo(self):
        self.assertIn("nothing to undo", self.err("undo"))
        self.assertIn("nothing to redo", self.err("redo"))
        self.ok("tempo 100")
        self.ok("undo")
        self.err("undo")
        self.ok("redo")
        self.assertIn("nothing to redo", self.err("redo"))

    def test_a_new_edit_clears_redo(self):
        self.ok("tempo 100")
        self.ok("undo")
        self.ok("tempo 110")
        self.assertIn("nothing to redo", self.err("redo"))

    def test_any_kind_of_edit_is_undone(self):
        edits = ["track add a click.wav x...", "track a gain -3", "track a pattern X...", "track a fx add comp",
                 "lfo add w", "lfo w to a gain 3", "master gain -2", "loop 3", "track a step 5 gain -3",
                 "track a mute", "track a rename b"]
        for cmd in edits:
            before = normal(self.ok("status json"))
            self.ok(cmd)
            self.assertNotEqual(normal(self.ok("status json")), before, cmd)
        for _ in edits:
            self.ok("undo")
        self.assertEqual(self.status()["tracks"], [])
        self.err("undo")

    def test_looking_is_not_an_edit(self):
        self.ok("track add a click.wav x... ; track a fx add comp")
        for cmd in ["status", "status json", "help", "track a pattern", "track a fx", "track a fx comp", "track a step 1",
                    "plugin list", "samples", "track a sample", "help track"]:
            self.ok(cmd)
        self.ok("undo")
        self.assertEqual(self.status()["tracks"], [])

    def test_transport_is_not_an_edit(self):
        self.ok("tempo 100")
        self.ok("play ; pause ; rewind ; stop ; samples play kick.wav ; samples stop")
        self.ok("undo")
        self.assertEqual(self.bpm(), 120)

    def test_failed_commands_leave_no_history(self):
        self.ok("tempo 100")
        self.err("tempo 5")
        self.err("track nosuch gain 1")
        self.ok("undo")
        self.assertEqual(self.bpm(), 120)

    def test_undo_does_not_touch_the_transport(self):
        self.ok("tempo 100 ; play")
        self.ok("tempo 90")
        self.ok("undo")
        self.assertTrue(self.status()["playing"])
        self.ok("pause ; tempo 80")
        self.ok("undo")
        self.assertFalse(self.status()["playing"])

    def test_undo_changes_what_is_rendered(self):
        self.ok("track add a click.wav X...............")
        self.ok("track a gain -20")
        quiet = self.render()[0].peak()
        self.ok("undo")
        self.assertGreater(self.render()[0].peak(), quiet * 5)

    def test_history_holds_200_steps(self):
        for i in range(205):
            self.ok(f"tempo {100 + i % 50}")
        for _ in range(200):
            self.ok("undo")
        self.assertIn("nothing to undo", self.err("undo"))


class LastUnsaved(ProjectTest):
    """Quitting with unsaved work leaves it in projects/last_unsaved.tb."""

    def quit(self):
        self.d.request("quit")
        self.d.proc.wait(10)

    def last(self):
        return os.path.join(self.root, "projects", "last_unsaved.tb")

    def last_text(self):
        with open(self.last()) as f:
            return f.read()

    def test_unsaved_work_is_kept(self):
        self.ok("track add k click.wav x... ; tempo 101")
        self.quit()
        self.assertTrue(os.path.exists(self.last()))
        text = self.last_text()
        self.assertIn("tempo 101", text)
        self.assertIn("track add k", text)

    def test_it_loads_back_as_it_was(self):
        self.rich()
        before = normal(self.ok("status json"))
        self.quit()
        self.d.start()
        self.ok("load last_unsaved")
        self.assertEqual(normal(self.ok("status json")), before)

    def test_nothing_to_save_leaves_no_file(self):
        self.quit()
        self.assertFalse(os.path.exists(self.last()))

    def test_a_quit_without_changes_keeps_the_earlier_rescue(self):
        with open(self.last(), "w") as f:
            f.write("tempo 77\n")
        self.quit()
        self.assertEqual(self.last_text(), "tempo 77\n")

    def test_saved_work_is_not_unsaved(self):
        self.ok("track add k click.wav x...")
        self.ok("save mine.tb")
        self.quit()
        self.assertFalse(os.path.exists(self.last()))

    def test_edits_after_a_save_are_unsaved(self):
        self.ok("track add k click.wav x... ; save mine.tb")
        self.ok("tempo 90")
        self.quit()
        self.assertIn("tempo 90", self.last_text())

    def test_undo_after_a_save_counts_as_a_change(self):
        self.ok("tempo 90")
        self.ok("save mine.tb")
        self.ok("undo")
        self.quit()
        self.assertTrue(os.path.exists(self.last()))

    def test_a_loaded_project_is_clean(self):
        self.project("p.tb", "tempo 100\n")
        self.ok("load p.tb")
        self.quit()
        self.assertFalse(os.path.exists(self.last()))

    def test_a_signal_saves_too(self):
        import signal
        self.ok("tempo 90")
        self.d.proc.send_signal(signal.SIGTERM)
        self.d.proc.wait(10)
        self.assertTrue(os.path.exists(self.last()))

    def test_a_failed_command_is_not_a_change(self):
        self.err("track nosuch gain 3")
        self.quit()
        self.assertFalse(os.path.exists(self.last()))

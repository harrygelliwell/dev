"""Writing plugins: tb plugin build compiles plugins/<name>/<name>.cpp and swaps running instances."""
import os
import time

from tbtest import TbTest

TEMPLATE = """
#include "tb_plugin.h"
static const tb_param_info params[] = {
    {"amount", "Amount", "x", 0, 2, 1},
    %(extra_param)s
};
struct S { float a = 1; };
static void* create(float, int) { return new S; }
static void destroy(void* p) { delete static_cast<S*>(p); }
static void set_param(void* p, int i, float v) { if (i == 0) static_cast<S*>(p)->a = v; }
static void process(void* p, const float* const* in, float* const* out, int n) {
    float a = static_cast<S*>(p)->a * %(factor)sf;
    for (int i = 0; i < n; i++) { out[0][i] = in[0][i] * a; out[1][i] = in[1][i] * a; }
}
static const tb_plugin plugin = {TB_PLUGIN_API, "%(name)s", "Test amp", %(count)d, params, create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
"""


class Plugins(TbTest):
    def setUp(self):
        super().setUp()
        self.click("dc.wav", 6000, 0.5)
        self.ok("track add a dc.wav X" + "." * 15)

    def source(self, name, factor="0.5", extra=True):
        text = TEMPLATE % {"name": name, "factor": factor, "count": 2 if extra else 1,
                           "extra_param": '{"other", "Other", "x", 0, 1, 0},' if extra else ""}
        os.makedirs(os.path.join(self.root, "plugins", name), exist_ok=True)
        path = os.path.join(self.root, "plugins", name, name + ".cpp")
        before = os.stat(path).st_mtime_ns if os.path.exists(path) else 0
        with open(path, "w") as f:
            f.write(text)
        if os.stat(path).st_mtime_ns <= before:  # a new version must look newer
            os.utime(path, ns=(before + 10 ** 7, before + 10 ** 7))

    def level(self):
        return self.render()[0].mean(3000, 5000)

    def test_build_a_new_plugin(self):
        self.source("myamp")
        self.assertNotIn("myamp", self.ok("plugin list"))
        self.assertEqual(self.ok("plugin build myamp"), "myamp: built\n")
        self.assertIn("myamp - Test amp", self.ok("plugin list"))
        self.assertIn("amount  (Amount: 0..2 x, default 1)", self.ok("plugin info myamp"))

    def test_the_new_plugin_works_as_an_effect(self):
        self.source("myamp")
        self.ok("plugin build myamp")
        self.ok("track a fx add myamp")
        self.assertAlmostEqual(self.level(), 0.25, places=3)
        self.ok("track a myamp amount 2")
        self.assertAlmostEqual(self.level(), 0.5, places=3)

    def test_building_again_without_changes(self):
        self.source("myamp")
        self.ok("plugin build myamp")
        self.assertEqual(self.ok("plugin build myamp"), "myamp: up to date\n")

    def test_a_changed_source_is_swapped_in_while_the_effect_runs(self):
        self.source("myamp")
        self.ok("plugin build myamp")
        self.ok("track a fx add myamp amount=2")
        self.assertAlmostEqual(self.level(), 0.5, places=3)
        self.source("myamp", factor="0.25")
        self.assertEqual(self.ok("plugin build myamp"), "myamp: built\n")
        self.assertAlmostEqual(self.level(), 0.25, places=3)  # new code, same param value (2)
        self.assertEqual(self.track("a")["fx"][0]["params"]["amount"], 2)

    def test_a_compile_error_is_reported_and_the_old_version_stays(self):
        self.source("myamp")
        self.ok("plugin build myamp")
        self.ok("track a fx add myamp")
        with open(os.path.join(self.root, "plugins", "myamp", "myamp.cpp"), "a") as f:
            f.write("\nthis is not C++;\n")
        text = self.err("plugin build myamp")
        self.assertIn("compile failed", text)
        self.assertIn("myamp.cpp", text)  # the compiler's message
        self.assertAlmostEqual(self.level(), 0.25, places=3)

    def test_a_plugin_that_does_not_compile_is_not_listed(self):
        os.makedirs(os.path.join(self.root, "plugins", "broken"))
        with open(os.path.join(self.root, "plugins", "broken", "broken.cpp"), "w") as f:
            f.write("int main( {")
        self.err("plugin build broken")
        self.assertNotIn("broken", self.ok("plugin list"))

    def test_a_missing_source(self):
        self.assertIn("no such plugin source: plugins/nothing/nothing.cpp", self.err("plugin build nothing"))

    def test_a_source_without_the_entry_point(self):
        os.makedirs(os.path.join(self.root, "plugins", "noentry"))
        with open(os.path.join(self.root, "plugins", "noentry", "noentry.cpp"), "w") as f:
            f.write("int unrelated() { return 1; }\n")
        self.assertIn("tb_plugin_entry", self.err("plugin build noentry"))
        self.assertNotIn("noentry", self.ok("plugin list"))

    def test_build_without_names_builds_all(self):
        self.source("myamp")
        text = self.ok("plugin build")
        self.assertIn("myamp: built", text)
        for name in ["comp", "delay", "filter", "gain", "poly"]:
            self.assertIn(f"{name}: up to date", text)

    def test_a_removed_param_does_not_break_old_projects(self):
        self.source("myamp")
        self.ok("plugin build myamp")
        self.ok("track a fx add myamp amount=2 other=0.5")
        self.ok("lfo add w ; lfo w to a myamp other 0.2 ; track a step 1 myamp other 0.3 ; track a step 1 gain -3")
        self.ok("save p.tb")
        self.source("myamp", extra=False)
        self.ok("plugin build myamp")
        self.assertIn("amount", self.ok("plugin info myamp"))
        self.assertNotIn("other", self.ok("plugin info myamp"))
        self.ok("status")
        self.render()
        text = self.ok("load p.tb")  # a project from the older plugin version
        self.assertIn("warning: myamp: param 'other' no longer exists, skipped", text)  # the effect's value
        self.assertIn("warning: skipped 'lfo w to a myamp other 0.2'", text)  # and the route to it
        self.assertEqual(self.lfo("w")["routes"], [])
        self.assertIn("warning: skipped 'track a step 1 myamp other 0.3'", text)  # and the lock
        self.assertEqual([l["param"] for l in self.track("a")["locks"]], ["gain"])  # the others are kept
        self.assertAlmostEqual(self.level(), 0.5 * 10 ** (-3 / 20), places=3)  # amount=2 * 0.5, the gain lock -3 dB

    def test_the_plugin_is_loaded_at_startup(self):
        self.source("myamp")
        d2 = self.d
        self.d.request("quit")
        self.d.proc.wait(10)
        self.d.start()
        self.assertIn("myamp - Test amp", self.ok("plugin list"))

    def test_an_instrument_has_note_functions(self):
        # poly is one: it can be a track's instrument, effects cannot
        self.ok("track add lead synth poly")
        self.assertIn("is an effect", self.err("track add bad synth gain"))

"""Perform mode: `tbd --context` and the /perform skill that injects it."""
import os
import subprocess

from tbtest import TbTest, ROOT


class Context(TbTest):
    def context(self):
        # no socket involved: the test daemon keeps running next to it
        p = subprocess.run([os.path.join(self.root, "build/tbd"), "--context"], cwd=self.root, capture_output=True, text=True, timeout=60)
        self.assertEqual(p.returncode, 0, p.stderr)
        return p.stdout

    def test_it_holds_help_plugins_samples_and_projects(self):
        text = self.context()
        for part in ("## Commands", "## Plugins", "## Samples", "## Projects"):
            self.assertIn(part, text)
        self.assertEqual(text.split("```\n")[1], self.ok("help"))  # exactly the help the daemon gives
        self.assertIn("filter - Resonant filter", text)
        self.assertIn("cutoff", text)
        self.assertIn("\nkick909\n", text)  # samples without the extension

    def test_it_lists_the_macros(self):
        self.assertIn("sidechain", self.context())

    def test_projects_are_listed_by_name(self):
        self.project("mine.tb", "tempo 100\n")
        self.assertIn("\nmine\n", self.context())

    def test_usage_mentions_it(self):
        p = subprocess.run([os.path.join(self.root, "build/tbd"), "--help"], capture_output=True, text=True)
        self.assertIn("--context", p.stdout)


class Skill(TbTest):
    skill = os.path.join(ROOT, ".claude/skills/perform")

    def skill_text(self):
        with open(os.path.join(self.skill, "SKILL.md")) as f:
            return f.read()

    def test_the_skill_is_there_and_starts_only_on_request(self):
        text = self.skill_text()
        head = text.split("---")[1]
        self.assertIn("name: perform", head)
        self.assertIn("disable-model-invocation: true", head)  # dev mode stays the default
        self.assertIn("!`.claude/skills/perform/context.sh`", text)

    def test_the_commands_it_names_exist(self):
        text = self.skill_text()
        help_text = self.ok("help")
        for cmd in ("pattern add", "switch <pattern>", "song set", "view pattern|song", "loop <from> <to>", "undo", "render", "save", "load"):
            self.assertIn(cmd, help_text)
        for word in ("pattern add", "song set", "view song|pattern", "render", "undo"):
            self.assertIn(word, text)

    def test_the_script_never_fails_and_says_what_is_missing(self):
        script = os.path.join(self.skill, "context.sh")
        self.assertTrue(os.access(script, os.X_OK))
        # a copy of the tree around a tbd that is not running: its state is "not running", the reference is there
        root = os.path.join(self.tmp, "proj")
        os.makedirs(os.path.join(root, ".claude/skills/perform"))
        os.symlink(os.path.join(self.root, "build"), os.path.join(root, "build"))
        for name in ("projects", "plugins", "include", "samples", "macros.tb"):
            os.symlink(os.path.join(self.root, name), os.path.join(root, name))
        copy = os.path.join(root, ".claude/skills/perform/context.sh")
        with open(copy, "w") as f, open(script) as src:
            f.write(src.read())
        os.chmod(copy, 0o755)
        self.d.stop()
        p = subprocess.run([copy], capture_output=True, text=True, timeout=60)
        self.assertEqual(p.returncode, 0)
        self.assertIn("## Commands", p.stdout)
        self.assertIn("tbd is not running", p.stdout)

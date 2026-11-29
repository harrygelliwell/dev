"""The TUI over a pty: keys and the mouse become ordinary commands.

tbd runs in a terminal of 100x30 here. Screen layout (1-based rows and columns, as in mouse reports):
pattern view: row 2 pattern tabs, row 4 = first track, step cells from column 35 (a beat is 5 columns wide
when all bars fit); song view: row 5 = first pattern, bar cells from column 19, 4 columns per bar.
"""
import fcntl
import os
import pty
import re
import signal
import struct
import subprocess
import termios
import threading
import time

from tbtest import TbTest, write_wav

PRESS, RIGHT, DRAG = 0, 2, 32


def step_col(step):
    """Column of a step of bar 1 in the pattern view."""
    return 35 + step // 4 * 5 + step % 4


def bar_col(bar):
    """Column of the (0-based) bar's cell in the song view."""
    return 19 + bar * 4


class TuiTest(TbTest):
    def setUp(self):
        super().setUp()
        self.d.stop()  # a daemon with a terminal instead
        master, slave = pty.openpty()
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
        self.master = master
        env = dict(os.environ, TB_SOCKET=self.d.sock)
        self.d.proc = subprocess.Popen([os.path.join(self.d.root, "build/tbd"), "--offline"], env=env, cwd=self.d.root,
                                       stdin=slave, stdout=slave, stderr=slave)
        os.close(slave)
        self.screen = bytearray()
        threading.Thread(target=self.drain, daemon=True).start()  # tbd blocks when nobody reads its frames
        self.addCleanup(self.shutdown)
        for _ in range(500):
            try:
                self.d.request("status")
                break
            except OSError:
                time.sleep(0.02)
        self.click()
        self.ok("track add k click.wav ; track add h click.wav ; pattern add b ; switch 1")

    def drain(self):
        while True:
            try:
                data = os.read(self.master, 65536)
            except OSError:
                return
            if not data:
                return
            self.screen += data

    def shutdown(self):
        try:
            self.d.request("quit")
            self.d.proc.wait(5)
        except Exception:
            self.d.proc.kill()
        self.d.proc = None
        os.close(self.master)

    def send(self, data):
        os.write(self.master, data.encode())
        if data == "\x1b":
            time.sleep(0.12)  # tbd takes a lone Esc for one after 100 ms
        # tbd reads the input and draws in one loop pass, and serves one socket request per pass: after the
        # second reply the input is processed, and the frame that follows shows it.
        self.d.request("status")
        self.d.request("status")
        mark = len(self.screen)
        deadline = time.time() + 2
        while len(self.screen) == mark and time.time() < deadline:
            time.sleep(0.002)
        n = -1
        while n != len(self.screen):  # the frame is complete when nothing more arrives
            n = len(self.screen)
            time.sleep(0.005)

    def mouse(self, button, x, y, up=False):
        self.send(f"\x1b[<{button};{x};{y}{'m' if up else 'M'}")

    def click_at(self, x, y, button=PRESS):
        self.mouse(button, x, y)
        self.mouse(button, x, y, up=True)

    def drag(self, path, button=PRESS):
        """Press at the first point, move over the others, release at the last."""
        self.mouse(button, *path[0])
        for p in path[1:]:
            self.mouse(button + DRAG, *p)
        self.mouse(button, *path[-1], up=True)

    def pattern(self, track="k", pattern=None):
        if pattern:
            self.ok(f"switch {pattern}")
        return self.track(track)["pattern"].replace(" ", "")

    # ---- views and patterns

    def test_f1_f2_switch_the_view(self):
        self.send("\x1bOQ")
        self.assertEqual(self.status()["view"], "song")
        self.send("\x1bOP")
        self.assertEqual(self.status()["view"], "pattern")
        self.send("\x1b[12~")
        self.assertEqual(self.status()["view"], "song")
        self.send("\x1b[11~")
        self.assertEqual(self.status()["view"], "pattern")

    def test_pgdn_pgup_switch_the_pattern(self):
        self.send("\x1b[6~")
        self.assertEqual(self.status()["pattern"], 2)
        self.send("\x1b[6~")  # no further pattern
        self.assertEqual(self.status()["pattern"], 2)
        self.send("\x1b[5~")
        self.assertEqual(self.status()["pattern"], 1)

    def test_pgdn_behind_the_last_pattern_adds_one_empty_pattern(self):
        self.send("\x1b[6~")
        self.assertEqual(self.status()["pattern"], 2)
        self.send("\x1b[6~")  # the last one is empty: no second empty one
        self.assertEqual(len(self.status()["patterns"]), 2)
        self.ok("track k pattern x...")
        self.send("\x1b[6~")
        self.assertEqual(self.status()["pattern"], 3)
        self.send("\x1b[6~")
        self.assertEqual(len(self.status()["patterns"]), 3)

    def test_pgdn_switches_the_pattern_with_the_console_folded_and_in_the_song_view(self):
        self.fold()
        self.send("\x1b[6~")
        self.assertEqual(self.status()["pattern"], 2)
        self.send("\x1bOQ")
        self.send("\x1b[5~")
        self.assertEqual(self.status()["pattern"], 1)

    def test_ctrl_pgup_scrolls_the_log_instead(self):
        self.send("\x1b[6;5~")
        self.send("\x1b[5;5~")
        self.assertEqual(self.status()["pattern"], 1)

    def test_alt_pgup_removes_the_pattern(self):
        self.send("\x1b[6~")
        self.send("\x1b[5;3~")
        self.assertEqual([p["name"] for p in self.status()["patterns"]], ["p1"])
        self.ok("undo")
        self.assertEqual(len(self.status()["patterns"]), 2)
        self.send("\x1b[5;3~")  # the last one stays
        self.send("\x1b[5;3~")
        self.assertEqual(len(self.status()["patterns"]), 1)

    def test_alt_pgdn_duplicates_the_pattern_behind_the_current(self):
        self.ok("track k pattern x..x")
        self.send("\x1b[6;3~")
        s = self.status()
        self.assertEqual([p["name"] for p in s["patterns"]], ["p1", "p3", "b"])
        self.assertEqual(s["pattern"], 2)
        self.assertEqual(self.track("k")["pattern"], "x..x")
        self.send("\x1b[5~")
        self.assertEqual(self.track("k")["pattern"], "x..x")

    def test_tab_toggles_the_view(self):
        self.send("\t")
        self.assertEqual(self.status()["view"], "song")
        self.send("\t")
        self.assertEqual(self.status()["view"], "pattern")
        self.fold()
        self.fold()
        self.send("\t")
        self.assertEqual(self.status()["view"], "song")

    def test_ctrl_and_alt_arrows_do_not_switch_view_or_pattern(self):
        for k in ("\x1b[1;5C", "\x1b[1;3C", "\x1b[1;5B", "\x1b[1;3B"):
            self.send(k)
        self.assertEqual(self.status()["view"], "pattern")
        self.assertEqual(self.status()["pattern"], 1)

    def test_clicking_the_title_toggles_the_view(self):
        self.click_at(4, 1)
        self.assertEqual(self.status()["view"], "song")
        self.click_at(4, 1)
        self.assertEqual(self.status()["view"], "pattern")

    def test_the_squares_switch_the_pattern(self):
        # two patterns share the first square cell: the upper one first, the lower one if the upper is current
        self.click_at(18, 2)
        self.assertEqual(self.status()["pattern"], 2)
        self.click_at(18, 2)
        self.assertEqual(self.status()["pattern"], 1)
        self.click_at(30, 2)  # beyond the last pattern: nothing
        self.assertEqual(self.status()["pattern"], 1)

    def test_the_squares_cover_every_pattern(self):
        for i in range(4):
            self.ok(f"pattern add q{i}")  # 6 patterns: three cells
        self.click_at(20, 2)  # the third cell: patterns 5 and 6
        self.assertEqual(self.status()["pattern"], 5)
        self.click_at(20, 2)
        self.assertEqual(self.status()["pattern"], 6)

    def test_the_pattern_field_opens_a_menu(self):
        self.menu(4, 2)
        self.assertTrue(self.seen("patterns"))
        self.assertTrue(self.seen("+ new pattern"))
        self.send("2 b\r")
        self.assertEqual(self.status()["pattern"], 2)

    def test_the_menu_adds_and_duplicates(self):
        self.ok("track k pattern x...")
        self.menu(4, 2)
        self.send("duplicate\r")
        self.assertEqual(len(self.status()["patterns"]), 3)
        self.assertEqual(self.pattern("k"), "x...")  # the copy has the steps
        self.menu(4, 2)
        self.send("new pat\r")
        self.assertEqual(len(self.status()["patterns"]), 4)
        self.assertEqual(self.pattern("k"), "")

    def test_only_the_current_pattern_is_named(self):
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("1:p1"))
        self.assertFalse(self.seen("2:b"))

    def test_the_squares_are_half_blocks_in_two_colours(self):
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("\x1b[38;5;45;48;5;238m\u2580"))  # current above, other below

    # ---- the mouse in the pattern view

    def test_click_sets_a_step_and_right_click_clears_it(self):
        self.click_at(step_col(5), 4)
        self.assertEqual(self.pattern(), ".....x..........")
        self.click_at(step_col(5), 4, RIGHT)
        self.assertEqual(self.pattern(), "................")

    def test_clicking_the_second_track(self):
        self.click_at(step_col(0), 5)
        self.assertEqual(self.pattern("h"), "x...............")
        self.assertEqual(self.pattern("k"), "")

    def test_drag_paints_horizontally(self):
        self.drag([(step_col(2), 4), (step_col(3), 4), (step_col(4), 4), (step_col(6), 4)])
        self.assertEqual(self.pattern(), "..xxx.x.........")

    def test_dragging_up_raises_the_velocity(self):
        self.drag([(step_col(2), 5), (step_col(2), 4), (step_col(2), 3)])
        self.assertEqual(self.pattern("h"), "..9.............")  # 7 + 2 rows
        self.assertEqual(self.pattern("k"), "")

    def test_dragging_down_lowers_it(self):
        self.drag([(step_col(2), 4), (step_col(2), 5), (step_col(2), 7)])
        self.assertEqual(self.pattern("k"), "..4.............")  # 7 - 3 rows

    def test_the_velocity_is_clamped_to_1_9(self):
        self.drag([(step_col(0), 4), (step_col(0), 20)])
        self.drag([(step_col(1), 4), (step_col(1), 1)])
        self.assertEqual(self.pattern("k"), "19..............")

    def test_a_velocity_drag_starts_from_the_steps_velocity_and_keeps_its_modifiers(self):
        self.ok("track k pattern X:c3[2].o.............")
        self.drag([(step_col(0), 4), (step_col(0), 5)])  # 9 - 1
        self.drag([(step_col(2), 4), (step_col(2), 3)])  # ghost 4 + 1
        self.assertEqual(self.pattern("k"), "8:c3[2].5.............")

    def test_leaving_the_row_and_coming_back_still_sets_the_velocity(self):
        self.drag([(step_col(0), 4), (step_col(3), 4), (step_col(3), 5), (step_col(5), 4)])
        self.assertEqual(self.pattern("k"), "7...............")  # only the pressed step, unchanged velocity

    def test_a_velocity_drag_is_one_undo_step(self):
        self.drag([(step_col(1), 4), (step_col(1), 3)])
        self.ok("undo")
        self.assertEqual(self.pattern("k"), "")

    def test_right_drag_up_down_does_not_change_velocity(self):
        self.ok("track k pattern x...............")
        self.drag([(step_col(0), 4), (step_col(0), 3)], RIGHT)
        self.assertEqual(self.pattern("k"), "................")

    def test_right_drag_clears(self):
        self.ok("track k pattern xxxxxxxx........")
        self.drag([(step_col(1), 4), (step_col(2), 4), (step_col(3), 4)], RIGHT)
        self.assertEqual(self.pattern(), "x...xxxx........")

    def test_a_drag_is_one_undo_step(self):
        self.drag([(step_col(0), 4), (step_col(1), 4), (step_col(2), 4)])
        self.assertEqual(self.pattern("k"), "xxx.............")
        self.ok("undo")
        self.assertEqual(self.pattern("k"), "")

    def test_the_gap_between_beats_is_not_a_step(self):
        self.click_at(step_col(3) + 1, 4)  # the column between beat 1 and 2
        self.assertEqual(self.pattern(), "")

    def test_clicks_edit_the_current_pattern(self):
        self.ok("switch b")
        self.click_at(step_col(1), 4)
        self.assertEqual(self.pattern("k"), ".x..............")
        self.assertEqual(self.pattern("k", 1), "")

    # ---- the mouse in the song view

    def song_view(self):
        self.send("\x1bOQ")

    def test_click_places_the_pattern_of_that_row(self):
        self.song_view()
        self.click_at(bar_col(2), 5)  # row 1 = p1
        self.click_at(bar_col(3), 6)  # row 2 = b
        self.assertEqual(self.status()["song"], [0, 0, 1, 2])

    # ---- automations in the song view: row 7-9 = the first one (3 rows), then "+ automation"

    def auto_points(self, target="k gain"):
        return next(a for a in self.status()["autos"] if a["target"] == target)["points"]

    def test_a_click_in_an_automation_sets_a_point_by_the_row(self):
        self.ok("auto k gain add")
        self.song_view()
        self.click_at(bar_col(1), 7)  # the top row: about 5/6 of -96..24 dB
        self.click_at(bar_col(2) + 2, 9)  # the bottom row, half a bar later
        self.assertEqual(self.auto_points(), [{"bar": 2, "value": 4}, {"bar": 3.5, "value": -76}])

    def test_enter_on_the_label_moves_the_curve_to_another_target(self):
        self.ok("auto k gain set 2 -36")
        self.song_view()
        self.send("\x1b[B\x1b[B\x1b[D")  # down to the automation, Left of the first bar: its label
        self.send("x")  # (does nothing there)
        self.assertEqual(self.auto_points(), [{"bar": 2, "value": -36}])
        self.send("\rk pan\r")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k pan"])
        self.assertEqual(self.auto_points("k pan"), [{"bar": 2, "value": -1}])  # cut to -1..1

    def test_the_label_menu_has_a_target_submenu(self):
        self.ok("auto k gain set 2 -0.5")
        self.song_view()
        self.click_at(3, 7)
        self.send("\x1b[B\x1b[B\r")  # from the mouse there is no set…: linear, step, target…
        self.send("k pan\r")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k pan"])

    def test_esc_opens_and_closes_the_console_in_the_song_view(self):
        self.song_view()
        self.send("\x1b")
        time.sleep(0.4)  # the console slides open
        self.send("tempo 95\r")
        self.assertEqual(self.status()["bpm"], 95)
        self.send("\x1b")  # closes it again
        time.sleep(0.4)
        self.send("tempo\r")  # folded: the keys drive the cursor, nothing is run
        self.send("\x1b")
        self.assertEqual(self.status()["bpm"], 95)

    def test_a_long_automation_name_does_not_shift_the_curve(self):
        self.ok("track add a_very_long_track_name click.wav ; auto a_very_long_track_name gain set 2 -36")
        self.song_view()
        self.click_at(bar_col(1), 8, RIGHT)  # the point is still where the bar is
        self.assertEqual(self.auto_points("a_very_long_track_name gain"), [])

    def test_dragging_a_point_moves_it_and_is_one_undo_step(self):
        self.ok("auto k gain set 2 -36")
        self.song_view()
        self.drag([(bar_col(1), 8), (bar_col(2), 8), (bar_col(3) + 1, 9)])
        self.assertEqual(self.auto_points(), [{"bar": 4.25, "value": -76}])
        self.ok("undo")
        self.assertEqual(self.auto_points(), [{"bar": 2, "value": -36}])

    def test_right_click_removes_a_point(self):
        self.ok("auto k gain set 2 -36 ; auto k gain set 3 -6")
        self.song_view()
        self.click_at(bar_col(1), 8, RIGHT)
        self.assertEqual(self.auto_points(), [{"bar": 3, "value": -6}])

    def test_keys_set_step_and_remove_a_point_of_the_cursor_bar(self):
        self.ok("auto k gain add")
        self.song_view()
        self.send("\x1b[B\x1b[B")  # down to the automation
        self.send("x")  # a point on the curve (nothing yet: the lowest value)
        self.assertEqual(self.auto_points(), [{"bar": 1, "value": -96}])
        self.send("\x1b[1;3A")  # Alt+Up
        self.assertAlmostEqual(self.auto_points()[0]["value"], -93.6, places=2)
        self.send("\x1b[C.")
        self.assertEqual(len(self.auto_points()), 1)  # (no point at bar 2)
        self.send("\x1b[D\x1b[3~")
        self.assertEqual(self.auto_points(), [])

    def test_a_wider_window_widens_the_name_column_for_a_long_track_name(self):
        self.ok("track add sc_kick_lead click.wav")
        self.screen.clear()
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
        self.d.proc.send_signal(signal.SIGWINCH)
        self.send("")
        self.assertTrue(self.seen("sc_kick_lead"))
        row = next(l for l in self.lines(30, 120) if "sc_kick_lead" in l)
        self.assertTrue(row[3:].startswith("sc_kick_lead"), row)
        self.assertGreaterEqual(row.index("dB"), 16)  # the gain sits behind the name

    def test_a_wider_window_shows_a_long_lfo_name_whole(self):
        self.ok("lfo add sc_kick_lead sawdown 1/8")
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
        self.d.proc.send_signal(signal.SIGWINCH)
        self.send("")
        self.assertTrue(self.seen("sc_kick_lead"))
        self.screen.clear()  # (frames of the old size may still have been on their way)
        self.send("")
        self.assertTrue(self.seen("sc_kick_lead"))
        self.assertFalse(self.seen("sc_k…ead"))

    def test_d_copies_the_automation_to_another_target(self):
        self.ok("auto k gain set 2 -36")
        self.song_view()
        self.send("\x1b[B\x1b[B")  # down to the automation
        self.send("d")
        self.assertTrue(self.seen("copy k gain to"))
        self.send("k pan\r")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k gain", "k pan"])
        self.assertEqual(self.auto_points(), [{"bar": 2, "value": -36}])

    def test_the_automation_menu_copies_too(self):
        self.ok("auto k gain set 2 -36")
        self.song_view()
        self.send("\x1b[B\x1b[B\r")
        self.send("copy")
        self.send("\r")
        self.send("k pan\r")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k gain", "k pan"])

    def test_the_plus_row_adds_an_automation_and_its_menu_sets_the_shape(self):
        self.song_view()
        self.send("\x1b[B" * 2 + "\r")
        self.assertTrue(self.seen("automate"))
        self.send("k gain\r")
        self.assertEqual([a["target"] for a in self.status()["autos"]], ["k gain"])
        self.send("\r\x1b[B\x1b[B\r")  # the cursor is on the new automation: Enter, past set… and linear to step
        self.assertEqual(self.status()["autos"][0]["shape"], "step")

    def test_right_click_removes(self):
        self.ok("song set p1 1 4")
        self.song_view()
        self.click_at(bar_col(1), 5, RIGHT)
        self.assertEqual(self.status()["song"], [1, 0, 1, 1])

    def test_drag_horizontally(self):
        self.song_view()
        self.drag([(bar_col(1), 5), (bar_col(2), 5), (bar_col(3), 5)])
        self.assertEqual(self.status()["song"], [0, 1, 1, 1])

    def test_drag_vertically_the_last_row_wins_in_each_bar(self):
        self.song_view()
        self.drag([(bar_col(1), 5), (bar_col(1), 6)])
        self.assertEqual(self.status()["song"], [0, 2])

    def test_drag_diagonally(self):
        self.song_view()
        self.drag([(bar_col(0), 5), (bar_col(1), 5), (bar_col(2), 6), (bar_col(3), 6)])
        self.assertEqual(self.status()["song"], [1, 1, 2, 2])

    def test_right_drag_removes_several_bars(self):
        self.ok("song set p1 1 6")
        self.song_view()
        self.drag([(bar_col(1), 5), (bar_col(2), 5), (bar_col(3), 6)], RIGHT)
        self.assertEqual(self.status()["song"], [1, 0, 0, 0, 1, 1])

    def test_a_song_drag_is_one_undo_step(self):
        self.song_view()
        self.drag([(bar_col(0), 5), (bar_col(1), 5), (bar_col(2), 5)])
        self.ok("undo")
        self.assertEqual(self.status()["song"], [])

    def test_clicking_a_pattern_name_selects_it(self):
        self.song_view()
        self.click_at(6, 6)
        self.assertEqual(self.status()["pattern"], 2)

    def test_scrolling_sideways_moves_the_bars(self):
        self.song_view()
        self.mouse(65 + 8, 30, 8)  # Alt + wheel down: 4 bars to the right
        self.click_at(bar_col(0), 5)
        self.assertEqual(self.status()["song"], [0, 0, 0, 0, 1])

    def test_ctrl_scrolls_sideways_like_alt(self):
        self.song_view()
        self.mouse(65 + 16, 30, 8)  # Ctrl + wheel down: 4 bars to the right
        self.click_at(bar_col(0), 5)
        self.assertEqual(self.status()["song"], [0, 0, 0, 0, 1])

    def test_shift_scrolls_sideways_too(self):
        self.song_view()
        self.mouse(65 + 4, 30, 8)
        self.click_at(bar_col(0), 5)
        self.assertEqual(self.status()["song"], [0, 0, 0, 0, 1])

    def test_scrolling_back_stops_at_bar_1(self):
        self.song_view()
        self.mouse(64 + 8, 30, 8)
        self.mouse(64 + 16, 30, 8)
        self.click_at(bar_col(0), 5)
        self.assertEqual(self.status()["song"], [1])

    def test_end_and_home_scroll_in_time(self):
        self.fold()  # with the console folded they move the cursor
        self.ok("song set p1 40")
        self.song_view()
        self.send("\x1b[F")
        self.click_at(bar_col(0), 5)
        first = self.status()["song"]
        self.assertGreater(len(first), 40)  # a bar after the old end
        self.send("\x1b[H")
        self.click_at(bar_col(0), 5)
        self.assertEqual(self.status()["song"][0], 1)

    def test_wheel_scrolls_the_patterns(self):
        for i in range(25):
            self.ok(f"pattern add q{i}")
        self.song_view()
        self.mouse(65, 30, 8)
        self.mouse(65, 30, 8)
        self.click_at(bar_col(0), 5)  # the first visible row is now the third pattern
        self.assertEqual(self.status()["song"], [3])

    def test_mouse_works_in_a_smaller_window(self):
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        self.send("")
        self.song_view()
        self.click_at(bar_col(1), 5)
        self.assertEqual(self.status()["song"], [0, 1])

    # ---- the loop markers

    def loop_row(self):
        return 4

    def loop_drag(self, *bars):
        self.song_view()
        self.drag([(bar_col(b), self.loop_row()) for b in bars])
        return self.status()["song_loop"]

    def test_drag_the_start_marker(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(2, 1, 0), [1, 6])

    def test_drag_the_end_marker(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(5, 6, 7), [3, 8])

    def test_drag_the_loop_keeps_its_length(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(3, 4, 5), [5, 8])

    def test_the_loop_stops_at_bar_1(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(3, 2, 1, 0), [1, 4])

    def test_a_marker_cannot_cross_the_other(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(2, 8), [6, 6])
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(5, 0), [3, 3])

    def test_a_drag_outside_the_loop_does_nothing(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(9, 7), [3, 6])
        self.assertEqual(self.loop_drag(0, 1), [3, 6])

    def test_both_markers_on_the_same_bar_switch_the_loop_off(self):
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(2, 5), [6, 6])  # the start onto the end
        self.assertFalse(self.status()["song_loop_on"])
        self.ok("loop 3 6")
        self.assertEqual(self.loop_drag(5, 2), [3, 3])  # the end onto the start
        self.assertFalse(self.status()["song_loop_on"])

    def test_markers_on_one_bar_are_pulled_apart_either_way(self):
        self.ok("loop 4 4")
        self.assertEqual(self.loop_drag(3, 6), [4, 7])
        self.ok("loop 4 4")
        self.assertEqual(self.loop_drag(3, 1), [2, 4])
        self.assertTrue(self.status()["song_loop_on"])

    def test_an_unchanged_loop_sends_nothing(self):
        self.ok("loop 3 6")
        self.ok("tempo 100")
        self.loop_drag(2, 2)
        self.loop_drag(3, 4, 3)
        self.ok("undo")  # undoes the tempo, so no `loop` got in between
        self.assertEqual(self.status()["bpm"], 120)

    def test_a_loop_drag_is_one_undo_step(self):
        self.ok("loop 3 6")
        self.loop_drag(2, 1, 0)
        self.ok("undo")
        self.assertEqual(self.status()["song_loop"], [3, 6])

    def test_right_button_does_not_move_markers(self):
        self.ok("loop 3 6")
        self.song_view()
        self.drag([(bar_col(2), self.loop_row()), (bar_col(0), self.loop_row())], RIGHT)
        self.assertEqual(self.status()["song_loop"], [3, 6])

    def test_dragging_past_the_visible_bars_is_clamped(self):
        self.ok("loop 3 6")
        self.song_view()
        self.drag([(bar_col(5), self.loop_row()), (99, self.loop_row())])
        end = self.status()["song_loop"][1]
        self.assertGreater(end, 6)
        self.assertLessEqual(end, 256)

    # ---- mute and solo

    def test_left_click_on_the_gain_mutes_and_toggles(self):
        self.click_at(14, 4)
        self.assertTrue(self.track("k")["mute"])
        self.assertFalse(self.track("h")["mute"])
        self.click_at(14, 4)
        self.assertFalse(self.track("k")["mute"])

    def test_right_click_on_the_gain_solos_and_toggles(self):
        self.click_at(14, 5, RIGHT)
        self.assertTrue(self.track("h")["solo"])
        self.click_at(14, 5, RIGHT)
        self.assertFalse(self.track("h")["solo"])

    def test_the_whole_gain_column_counts(self):
        self.click_at(13, 4)
        self.assertTrue(self.track("k")["mute"])
        self.click_at(21, 4)
        self.assertFalse(self.track("k")["mute"])

    # ---- popup menus

    def lines(self, rows=30, cols=100):
        """The screen as text lines: the last frame, with the absolute cursor moves applied."""
        g = [[" "] * cols for _ in range(rows)]
        r = c = i = 0
        text = bytes(self.screen).decode("utf8", "replace")
        while i < len(text):
            ch = text[i]
            m = re.match(r"\x1b\[([0-9;?<]*)([A-Za-z])", text[i:]) if ch == "\x1b" else None
            if m:
                arg, fn = m.groups()
                if fn == "H":
                    p = arg.split(";") + ["1", "1"]
                    r, c = int(p[0] or 1) - 1, int(p[1] or 1) - 1
                elif fn == "K":
                    g[r][c:] = [" "] * (cols - c)
                elif fn == "J":
                    g = [[" "] * cols for _ in range(rows)]
                i += len(m.group(0))
                continue
            if ch == "\r":
                c = 0
            elif ch == "\n":
                r += 1
            elif ch != "\x1b" and r < rows and c < cols:
                g[r][c] = ch
                c += 1
            i += 1
        return ["".join(row) for row in g]

    def seen(self, text):
        return text.encode() in bytes(self.screen)

    def menu(self, x, y):
        self.screen.clear()
        self.click_at(x, y)

    def sample_menu(self):
        """The track menu of k, one level down: the samples."""
        self.menu(5, 4)
        self.send("\x1b[C")

    def test_the_track_name_opens_a_menu_with_sample_envelope_and_free(self):
        self.menu(5, 4)
        for word in ("k · track", "sample…", "envelope…", "free"):
            self.assertTrue(self.seen(word), word)
        self.assertFalse(self.seen("kick808"))  # the samples are one level down

    def test_the_track_name_opens_the_sample_menu(self):
        self.sample_menu()
        self.assertTrue(self.seen("k · sample"))
        self.assertTrue(self.seen("kick808"))
        self.assertFalse(self.seen("kick808.wav"))  # unambiguous: no extension
        self.assertTrue(self.seen("type to filter"))

    def test_the_track_name_is_the_default_filter(self):
        self.sample_menu()  # "k": kick.wav, kick808.wav, kick909.wav, but not the snare
        self.assertTrue(self.seen("kick909"))
        self.assertFalse(self.seen("bass_c2"))
        self.send("\x7f")
        self.assertTrue(self.seen("bass_c2"))

    def test_the_name_filter_ignores_case_and_shows_all_if_nothing_matches(self):
        self.ok("track k rename KICK")
        self.sample_menu()
        self.assertTrue(self.seen("kick909"))
        self.assertFalse(self.seen("bass_c2"))
        self.screen.clear()
        self.send("\x1b")
        self.ok("track KICK rename zzz")
        self.sample_menu()
        self.assertTrue(self.seen("bass_c2"))

    def test_alt_up_down_select_a_sample_within_the_name_filter(self):
        self.send(self.LEFT_KEY * 2)  # the name
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["sample"], "kick.wav")
        self.send(self.ALT_DOWN)
        self.assertEqual(self.track("k")["sample"], "kick.wav")  # nothing above the first
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["sample"], "kick808.wav")

    def test_typing_filters_and_enter_chooses(self):
        self.sample_menu()
        self.send("\x7fkick8")
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "kick808.wav")

    def test_arrows_move_the_selection(self):
        self.sample_menu()
        self.send("\x7fkick")
        self.send("\x1b[B")
        self.send("\x1b[B")
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "kick909.wav")  # kick.wav, kick808.wav, kick909.wav

    def test_backspace_widens_the_filter(self):
        self.sample_menu()
        self.send("\x7fkick9\x7f\x7f\x7f\r")  # "ki" still matches kick.wav first
        self.assertEqual(self.track("k")["sample"], "kick.wav")

    def test_click_on_an_item_chooses_it(self):
        self.sample_menu()  # the menu opens below the click: items from row 7
        self.send("\x7f")  # without the name filter
        self.click_at(9, 8)
        self.assertEqual(self.track("k")["sample"], "bass_c2.wav")  # the second sample

    def test_hover_selects(self):
        self.sample_menu()
        self.send("\x7f")
        self.mouse(35, 9, 8)  # motion without a button
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "bass_c2.wav")

    def test_the_current_sample_is_preselected(self):
        self.ok("track k sample snare.wav")
        self.menu(5, 4)
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "snare.wav")

    def test_esc_closes_without_a_choice(self):
        self.menu(5, 4)
        self.send("\x1b")
        self.fold()
        self.send("tempo 90\r")  # goes to the command line now
        self.assertEqual(self.status()["bpm"], 90)
        self.assertTrue(self.track("k")["sample"].endswith("/click.wav"))

    def test_click_elsewhere_closes(self):
        self.menu(5, 4)
        self.click_at(95, 22)
        self.fold()
        self.send("tempo 80\r")
        self.assertEqual(self.status()["bpm"], 80)
        self.assertTrue(self.track("k")["sample"].endswith("/click.wav"))

    def test_no_match_chooses_nothing(self):
        self.menu(5, 4)
        self.send("zzzz\r")
        self.assertTrue(self.track("k")["sample"].endswith("/click.wav"))
        self.fold()
        self.send("tempo 70\r")
        self.assertEqual(self.status()["bpm"], 70)

    def test_a_synth_track_offers_instruments(self):
        self.ok("track add s synth poly")
        self.menu(5, 6)
        self.assertTrue(self.seen("s · instrument"))
        self.send("po\r")
        self.assertEqual([f["plugin"] for f in self.track("s")["fx"]], ["poly"])

    def test_a_midi_track_offers_channels(self):
        self.ok("track add m midi 1")
        self.menu(5, 6)
        self.send("channel 7\r")
        self.assertEqual(self.track("m")["channel"], 7)

    def test_plus_adds_an_effect(self):
        self.menu(56, 4)
        self.assertTrue(self.seen("add effect"))
        self.send("filt\r")
        self.assertEqual([f["plugin"] for f in self.track("k")["fx"]], ["filter"])
        self.assertEqual(self.track("h")["fx"], [])

    def test_plus_offers_effects_only(self):
        self.menu(56, 4)
        self.assertTrue(self.seen("filter"))
        self.assertFalse(self.seen("poly"))

    def test_an_effect_can_be_bypassed_and_switched_on(self):
        self.ok("track k fx add filter")
        self.click_at(58, 4)
        self.send("bypass\r")
        self.assertTrue(self.track("k")["fx"][0]["bypass"])
        self.click_at(58, 4)
        self.send("switch on\r")
        self.assertFalse(self.track("k")["fx"][0]["bypass"])

    def test_alt_up_down_steps_an_effect_param_in_its_menu(self):
        self.ok("track k fx add filter")
        self.click_at(58, 4)
        self.send("cutoff")
        self.send(self.ALT_UP)
        self.assertAlmostEqual(self.track("k")["fx"][0]["params"]["cutoff"], 2118.9, delta=1)  # a cutoff moves by ratio
        self.send("\x1b[1;4B")  # Alt+Shift+Down: the round value below
        self.assertAlmostEqual(self.track("k")["fx"][0]["params"]["cutoff"], 2000, delta=1)
        self.send("\x1b[1;4B")
        self.assertAlmostEqual(self.track("k")["fx"][0]["params"]["cutoff"], 1500, delta=1)
        self.send("\x1b[1;7A")  # Ctrl+Alt+Up: a fine step (1/48 octave)
        self.assertAlmostEqual(self.track("k")["fx"][0]["params"]["cutoff"], 1500 * 2 ** (1 / 48), delta=1)

    def test_a_plugin_with_groups_has_a_grid_view(self):
        self.ok("track add s synth poly")
        self.click_at(58, 6)
        for word in ("osc", "unison", "filter", "env", "out", "cutoff", "1200Hz", "wave1"):
            self.assertTrue(self.seen(word), word)
        self.send("\x1b[1;3B")  # Alt+Down on the first cell (pitch)
        self.assertLess(self.track("s")["fx"][0]["params"]["pitch"], 0)
        self.send("\x1b[B\x1b[1;3A")  # to the second group (unison), voices
        self.assertEqual(self.track("s")["fx"][0]["params"]["voices"], 2)
        self.send("\x7f")  # Backspace: back to the default
        self.assertEqual(self.track("s")["fx"][0]["params"]["voices"], 1)
        self.send("l")  # the list (menu) of the effect instead
        self.send("instr")
        self.assertTrue(self.seen("instrument…"))
        self.send("\x1b")
        self.click_at(58, 6)
        self.send("\x1b")  # closes the grid: the keys are the cursor's again (Space plays)
        self.send(" ")
        self.assertTrue(self.status()["playing"])

    def test_enter_types_a_value_in_the_cell_and_the_grid_stays_open(self):
        self.ok("track add s synth poly")
        self.click_at(58, 6)
        params = lambda: self.track("s")["fx"][0]["params"]
        self.send("\r")
        self.send("7")
        self.assertTrue(self.seen("7\u258f"))  # the typed value with a caret, in the cell
        self.send("\r")
        self.assertEqual(params()["pitch"], 7)
        self.send("\x1b[1;3A")  # the grid is still there: Alt+Up goes on from 7
        self.assertGreater(params()["pitch"], 7)
        self.send("\r5\x1b")  # Esc cancels the typing only
        self.assertGreater(params()["pitch"], 7)
        self.send("\x1b[1;3B")
        self.send("\x1b[1;3B")
        self.assertLessEqual(params()["pitch"], 7)

    def test_the_zerficker_grid_switches_a_group_on(self):
        self.ok("track k fx add zerficker")
        self.click_at(58, 4)
        for word in ("main", "select", "drive", "fold", "grit", "tape", "repeat", "vinyl", "route", "mix", "filter", "gain", "off"):
            self.assertTrue(self.seen(word), word)
        self.assertTrue(self.seen("DER MÄCHTIGE ZERFICKER"))  # the plugin's heading
        self.assertFalse(self.seen("gain into the tanh"))
        self.mouse(35, 46, 9)  # over drive amount: its full name and description
        self.assertTrue(self.seen("drive_amount: Drive: gain into the tanh"))
        params = lambda: self.track("k")["fx"][0]["params"]
        self.mouse(64, 46, 9)  # the wheel changes nothing
        self.mouse(65, 46, 9)
        self.assertEqual(params()["drive_amount"], 14)
        self.send("\x1b[1;3A")  # Alt+Up on the first cell: the main selector
        self.assertEqual(params()["main_select"], 1)
        self.assertEqual(params()["drive_route"], 0)
        self.send("\x1b[B" + "\x1b[C" * 2 + "\x1b[1;3A")  # the next group (drive), its route (behind its own params): on
        self.assertEqual(params()["drive_route"], 1)
        self.send("\x1b[1;3A")
        self.assertEqual(params()["drive_route"], 2)
        self.assertTrue(self.seen("select"))

    def test_same_named_cells_stand_in_the_same_column(self):
        self.ok("track k fx add zerficker")
        self.screen.clear()
        self.click_at(58, 4)
        lines = [l for l in self.lines() if "\u2502" in l]
        for word in ("route", "mix", "filter", "gain"):
            columns = {l.index(word) for l in lines if word in l and " select" not in l}
            self.assertEqual(len(columns), 1, f"{word}: {columns}")
        self.assertEqual(len({l.index("rate") for l in lines if " rate " in l}), 1)  # (crush, tape and chop)
        self.assertTrue(all("gain" not in l or l.rindex("gain") > 60 for l in lines if "\u2502" in l and "list" not in l and "main_" not in l))
        self.assertFalse(any(l.strip().startswith("\u2502") and l.count("route") > 1 for l in lines))  # (one row each, nothing wrapped)

    def test_up_and_down_keep_the_column_and_skip_the_groups_without_a_cell_there(self):
        self.ok("track k fx add zerficker")
        self.click_at(58, 4)
        params = lambda: self.track("k")["fx"][0]["params"]
        self.send("\x1b[B\x1b[B\x1b[1;3A")  # from main select (the first column): drive tone, then grit fuzz - fold has no cell there
        self.assertEqual(params()["drive_tone"], 9000)
        self.assertGreater(params()["grit_fuzz"], 60)
        self.send("\x1b[A\x1b[A\x1b[1;3A")  # and back up to the main select
        self.assertEqual(params()["main_select"], 1)
        self.send("\x1b[A\x1b[1;3A")  # nothing above: it stays
        self.assertEqual(params()["main_select"], 2)

    def test_the_grid_marks_the_groups_that_sound_with_a_dot(self):
        self.ok("track k fx add zerficker")
        self.click_at(58, 4)
        self.screen.clear()
        self.send("")
        self.assertFalse(self.seen("\u25cf"))
        self.ok("track k fx 1 clip_route=1")
        self.send("")
        self.assertTrue(self.seen("\u25cf"))

    def test_alt_up_down_steps_a_lock_in_the_lock_menu(self):
        self.ok("track k pattern x...............")
        self.send("\r")
        self.send("pan")
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["locks"], [{"step": 1, "param": "pan", "value": 0.04, "cond": ""}])
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.08)

    def test_an_effect_can_be_removed(self):
        self.ok("track k fx add filter ; track k fx add delay")
        self.click_at(58, 4)
        self.send("remove\r")
        self.assertEqual([f["plugin"] for f in self.track("k")["fx"]], ["delay"])

    def test_an_effect_can_be_replaced_in_place(self):
        self.ok("track k fx add filter ; track k fx add delay ; track k fx add eq")
        self.click_at(58, 4)
        self.send("repl\r")
        self.send("drive\r")
        self.assertEqual([f["plugin"] for f in self.track("k")["fx"]], ["drive", "delay", "eq"])

    def test_replacing_is_one_undo_step(self):
        self.ok("track k fx add filter ; track k fx add delay")
        self.click_at(58, 4)
        self.send("repl\r")
        self.send("drive\r")
        self.ok("undo")
        self.assertEqual([f["plugin"] for f in self.track("k")["fx"]], ["filter", "delay"])

    def test_the_last_effect_can_be_replaced(self):
        self.ok("track k fx add filter ; track k fx add delay")
        self.click_at(66, 4)  # " filter" then " delay"
        self.send("repl\r")
        self.send("drive\r")
        self.assertEqual([f["plugin"] for f in self.track("k")["fx"]], ["filter", "drive"])

    def test_the_effect_menu_lists_the_params_first_and_asks_for_the_value(self):
        self.ok("track k fx add filter")
        self.screen.clear()
        self.click_at(58, 4)
        self.assertTrue(self.seen("cutoff"))
        self.send("cutoff\r")
        self.send("1234\r")
        self.assertEqual(self.ok("track k fx filter cutoff").count("1234"), 1)

    def test_the_effect_menu_saves_and_loads_presets(self):
        self.ok("track k fx add filter cutoff=900")
        self.click_at(58, 4)
        self.send("presets")
        self.send("\r")
        self.assertTrue(self.seen("save\u2026"))
        self.send("\r")  # save… asks for the name in the console
        self.send("mine\r")
        self.assertTrue(os.path.exists(os.path.join(self.root, "plugins", "filter", "presets", "mine.pre")))
        self.ok("track k fx filter cutoff 300")
        self.click_at(58, 4)
        self.send("presets")
        self.send("\r")
        self.send("mine")
        self.send("\r")
        self.assertIn("900", self.ok("track k fx filter cutoff"))

    def test_a_synths_instrument_is_changed_not_removed(self):
        self.ok("track add s synth poly ; track s fx add filter")
        self.click_at(58, 6)
        self.send("l")  # (the grid is the default, l the list)
        self.send("instr")  # behind the params
        self.assertTrue(self.seen("instrument\u2026"))
        self.send("\r")
        self.assertTrue(self.seen("poly · instrument"))
        self.send("\r")
        self.assertEqual([f["plugin"] for f in self.track("s")["fx"]], ["poly", "filter"])

    def test_the_master_has_a_plus_too(self):
        self.click_at(36, 7)
        self.send("eq\r")
        self.assertEqual([f["plugin"] for f in self.status()["master"]["fx"]], ["eq"])

    def test_clicking_the_grid_still_paints_while_no_menu_is_open(self):
        self.click_at(step_col(2), 4)
        self.assertEqual(self.pattern("k"), "..x.............")

    # ---- dragging numbers

    def test_dragging_the_gain_up_and_down(self):
        self.drag([(14, 5), (14, 4), (14, 3)])
        self.assertEqual(self.track("h")["gain_db"], 2)
        self.drag([(14, 5), (14, 8)])
        self.assertEqual(self.track("h")["gain_db"], -1)  # from 2 down 3 rows
        self.assertFalse(self.track("h")["mute"])  # a drag is not a click

    def test_the_gain_is_limited(self):
        self.drag([(14, 4), (14, 1)])
        self.drag([(14, 5), (14, 30)])
        self.assertEqual(self.track("k")["gain_db"], 3)
        self.assertEqual(self.track("h")["gain_db"], -25)

    def test_a_gain_drag_is_one_undo_step(self):
        self.drag([(14, 5), (14, 4), (14, 3), (14, 2)])
        self.ok("undo")
        self.assertEqual(self.track("h")["gain_db"], 0)

    def test_dragging_the_master_gain(self):
        self.drag([(14, 7), (14, 5)])
        self.assertEqual(self.status()["master"]["gain_db"], 2)
        self.click_at(14, 7)  # a click on the master does nothing
        self.assertEqual(self.status()["master"]["gain_db"], 2)

    def test_dragging_the_tempo_down_raises_it(self):
        self.drag([(27, 1), (27, 4), (27, 11)])
        self.assertEqual(self.status()["bpm"], 130)

    def test_dragging_the_pattern_length(self):
        self.drag([(39, 1), (39, 3)])
        self.assertEqual(self.status()["patterns"][0]["bars"], 3)
        self.drag([(39, 1), (39, 1)])  # no movement: nothing
        self.assertEqual(self.status()["patterns"][0]["bars"], 3)

    def test_right_drag_on_the_gain_only_solos(self):
        self.drag([(14, 5), (14, 3)], RIGHT)
        self.assertEqual(self.track("h")["gain_db"], 0)

    # ---- the keyboard

    RIGHT_KEY, LEFT_KEY, UP_KEY, DOWN_KEY = "\x1b[C", "\x1b[D", "\x1b[A", "\x1b[B"
    CTRL_RIGHT, CTRL_DOWN = "\x1b[1;5C", "\x1b[1;5B"
    SHIFT_RIGHT = "\x1b[1;2C"
    ALT_UP, ALT_DOWN = "\x1b[1;3A", "\x1b[1;3B"

    def keys(self, key, n):
        """The same key n times, one at a time: an action reads the steps as drawn, so a command must be through first."""
        for _ in range(n):
            self.send(key)

    def fold(self):
        """Open or fold the console with ^: folded, the keys drive the cursor."""
        self.send("^")

    def test_esc_with_nothing_to_close_opens_the_console(self):
        self.send("\x1b")
        time.sleep(0.4)  # the console slides open
        self.send("tempo 95\r")
        self.assertEqual(self.status()["bpm"], 95)
        self.send("\x1b")  # closes it again, like ^
        time.sleep(0.4)
        self.send("tempo\r")  # folded: Enter opens the lock menu instead of running a command
        self.send("\x1b")
        self.assertEqual(self.status()["bpm"], 95)

    def test_the_console_is_folded_at_the_start_and_the_caret_opens_it(self):
        self.send("tempo\r")  # Enter opens the lock menu instead of running a command
        self.send("\x1b")
        time.sleep(0.3)
        self.assertEqual(self.status()["bpm"], 120)
        self.fold()
        self.send("tempo 90\r")
        self.assertEqual(self.status()["bpm"], 90)
        self.fold()
        self.send("x")  # folded again: the keys drive the cursor
        self.assertEqual(self.pattern("k"), "x...............")

    def test_a_folded_console_still_shows_the_last_message(self):
        self.ok("track k pattern x...")
        self.screen.clear()
        self.send(".")
        self.assertTrue(self.seen("k step 1.1.1 = ."))

    def test_x_and_dot_set_and_clear_the_step_under_the_cursor(self):
        self.send("x")
        self.assertEqual(self.pattern(), "x...............")  # the cursor starts on the first step of the first track
        self.send(".")
        self.assertEqual(self.pattern(), "................")

    def test_arrows_move_the_cursor_over_steps_and_tracks(self):
        self.send(self.RIGHT_KEY * 2 + "x" + self.DOWN_KEY + "x")
        self.assertEqual(self.pattern("k"), "..x.............")
        self.assertEqual(self.pattern("h"), "..x.............")
        self.send(self.UP_KEY + self.LEFT_KEY + "x")
        self.assertEqual(self.pattern("k"), ".xx.............")

    def test_shift_arrows_select_a_rectangle(self):
        self.send(self.CTRL_RIGHT * 3 + self.CTRL_DOWN + "x")
        self.assertEqual(self.pattern("k"), "xxxx............")
        self.assertEqual(self.pattern("h"), "xxxx............")
        self.ok("undo")  # one line, one undo step
        self.assertEqual(self.pattern("k"), "")

    def test_dot_on_a_selection_clears_it(self):
        self.ok("track k pattern xxxx............")
        self.send(self.CTRL_RIGHT * 3 + ".")
        self.assertEqual(self.pattern("k"), "................")

    def test_a_move_without_shift_drops_the_selection(self):
        self.send(self.CTRL_RIGHT * 2 + self.RIGHT_KEY + "x")
        self.assertEqual(self.pattern("k"), "...x............")

    def test_backspace_and_del_clear_the_selection(self):
        self.ok("track k pattern xxxxxxxx........")
        self.send(self.CTRL_RIGHT * 2 + "\x7f")
        self.assertEqual(self.pattern("k"), "...xxxxx........")
        self.send(self.RIGHT_KEY + "\x1b[3~")
        self.assertEqual(self.pattern("k"), "....xxxx........")

    def test_digits_set_the_velocity_and_keep_the_rest(self):
        self.ok("track k pattern x:c3[2]...............")
        self.send("5")
        self.assertEqual(self.pattern("k"), "5:c3[2]..............." )
        self.send(self.RIGHT_KEY + "3")
        self.assertEqual(self.pattern("k"), "5:c3[2]3.............." )

    def test_zero_makes_a_silent_step(self):
        self.ok("track k pattern x:c3[2]...............")
        self.send("0")
        self.assertEqual(self.pattern("k"), "_:c3[2]...............")
        self.send(self.RIGHT_KEY + "0")
        self.assertEqual(self.pattern("k"), "_:c3[2]_..............")

    def test_silent_steps_and_ghosts_are_drawn_as_themselves(self):
        self.ok("track k pattern _o..")
        self.screen.clear()
        self.send(self.RIGHT_KEY)
        self.assertTrue(self.seen("_\x1b[0m"))
        self.assertTrue(self.seen("o\x1b[0m"))
        self.assertTrue(self.seen("ghost note"))
        self.send(self.LEFT_KEY)
        self.assertTrue(self.seen("silent step"))

    def test_the_lock_menu_has_a_ghost_lock_submenu(self):
        self.ok("track k pattern o...")
        self.send("\r")
        self.send("ghost")
        self.send("\x1b[C")  # Right: into the submenu
        self.assertTrue(self.seen("ghost lock \u00b7 k"))
        self.assertTrue(self.seen("percent points"))
        self.send("vel")
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["ghost"]["vel"], -31)  # 1/50 of the range
        self.send("\x1b[1;4B")  # Shift: round, 10 steps
        self.assertEqual(self.track("k")["ghost"]["vel"], -40)

    def test_alt_up_adds_repeats_and_alt_down_removes_them(self):
        self.ok("track k pattern x{50%}" + "." * 15)
        self.send(self.ALT_UP)
        self.assertEqual(self.pattern("k"), "x{50%}[2]" + "." * 15)
        self.keys(self.ALT_UP, 2)
        self.assertEqual(self.pattern("k"), "x{50%}[4]" + "." * 15)
        self.keys(self.ALT_DOWN, 5)  # down to no repeat
        self.assertEqual(self.pattern("k"), "x{50%}" + "." * 15)

    def test_dropping_the_repeat_drops_its_condition(self):
        self.ok("track k pattern x[2]{4}" + "." * 15)
        self.send(self.ALT_DOWN)
        self.assertEqual(self.pattern("k"), "x" + "." * 15)

    def test_alt_up_leaves_a_rest_alone_and_works_on_a_selection(self):
        self.ok("track k pattern x.x" + "." * 13)
        self.send(self.CTRL_RIGHT * 2 + self.ALT_UP)
        self.assertEqual(self.pattern("k"), "x[2].x[2]" + "." * 13)

    def test_alt_left_right_move_the_microtiming_by_1_and_with_shift_by_10(self):
        self.ok("track k pattern x{50%}[2]" + "." * 15)
        self.keys("\x1b[1;3C", 2)
        self.assertEqual(self.pattern("k"), "x~2{50%}[2]" + "." * 15)
        self.keys("\x1b[1;3D", 3)
        self.assertEqual(self.pattern("k"), "x~-1{50%}[2]" + "." * 15)
        self.send("\x1b[1;3C")
        self.assertEqual(self.pattern("k"), "x{50%}[2]" + "." * 15)
        self.send("\x1b[1;4C")  # Alt+Shift
        self.assertEqual(self.pattern("k"), "x~10{50%}[2]" + "." * 15)
        self.keys("\x1b[1;4C", 6)  # limited to 50
        self.assertEqual(self.pattern("k"), "x~50{50%}[2]" + "." * 15)

    def test_shift_arrows_jump_by_sixteen_steps(self):
        self.ok("loop 2")
        self.send(self.SHIFT_RIGHT + "x")
        self.assertEqual(self.pattern("k"), "." * 16 + "x" + "." * 15)
        self.send("\x1b[1;2D" + "x")  # back to the start of the first block
        self.assertEqual(self.pattern("k"), "x" + "." * 15 + "x" + "." * 15)

    def test_shift_right_jumps_into_the_steps_and_a_second_one_goes_through(self):
        self.ok("track k fx add filter ; loop 2")
        self.send(self.LEFT_KEY * 2 + self.SHIFT_RIGHT)  # name -> gain
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["gain_db"], 0.5)
        self.send(self.SHIFT_RIGHT + "x")  # into the steps: the first one
        self.assertEqual(self.pattern("k")[0], "x")
        self.send(self.SHIFT_RIGHT + "\x1b[3~")  # Shift held: through the steps, to the effects
        self.assertEqual(self.track("k")["fx"], [])
        self.assertEqual(self.pattern("k"), "x" + "." * 31)

    def test_after_a_pause_shift_jumps_within_the_steps_again(self):
        self.ok("loop 2")
        self.send(self.LEFT_KEY + self.SHIFT_RIGHT)  # gain -> the first step
        time.sleep(0.8)  # Shift was let go
        self.send(self.SHIFT_RIGHT + "x")
        self.assertEqual(self.pattern("k"), "." * 16 + "x" + "." * 15)

    def test_shift_left_goes_back_into_the_steps_and_through(self):
        self.ok("track k fx add filter")
        self.send(self.RIGHT_KEY * 16)  # onto the effect
        self.send("\x1b[1;2D" + "x")  # into the steps (the last block start)
        self.assertEqual(self.pattern("k")[0], "x")
        self.send("\x1b[1;2D")  # through, to the gain
        self.send(self.ALT_UP)
        self.assertEqual(self.track("k")["gain_db"], 0.5)

    def test_left_of_the_name_wraps_to_the_effects(self):
        self.ok("track k fx add filter")
        self.send(self.LEFT_KEY * 2 + self.LEFT_KEY)  # name, then one more: the "+" behind the effects
        self.send(self.LEFT_KEY + "\x1b[3~")  # the last effect; Del removes it
        self.assertEqual(self.track("k")["fx"], [])

    def test_right_of_the_last_cell_wraps_to_the_name(self):
        self.ok("track k fx add filter")
        self.send(self.RIGHT_KEY * 17 + self.RIGHT_KEY)  # 16 steps, the effect, the "+", then one more: the name
        self.send("\r")
        self.assertTrue(self.seen("sample"))  # the name's menu (as with the track name click)

    def test_shift_in_the_steps_goes_on_to_the_effects_after_the_last_block(self):
        self.ok("track k fx add filter")
        self.send(self.SHIFT_RIGHT + "\x1b[3~")  # a 16-step pattern: the only block, then the effects
        self.assertEqual(self.track("k")["fx"], [])

    def test_ctrl_shift_selects_far(self):
        self.send("\x1b[1;6C" + "x")  # a whole block: steps 1-16
        self.assertEqual(self.pattern("k"), "x" * 16)

    def test_enter_on_a_step_opens_the_lock_menu(self):
        self.screen.clear()
        self.send("\r")
        self.assertTrue(self.seen("locks"))
        self.assertTrue(self.seen("pan"))
        self.send("pan\r")  # the console opens for the value
        self.assertTrue(self.seen("track 1 step 1 pan "))
        self.send("-0.5\r")
        self.assertEqual(self.track("k")["locks"], [{"step": 1, "param": "pan", "value": -0.5, "cond": ""}])
        self.send("x")  # the console is folded again
        self.assertEqual(self.pattern("k"), "x...............")

    def test_a_set_lock_is_marked_and_del_sets_the_default(self):
        self.ok("track k step 1 pan 0.3")
        self.screen.clear()
        self.send("\r")
        self.assertTrue(self.seen("\u25cf pan"))
        self.send("\x1b[3~")
        self.assertEqual(self.track("k")["locks"][0]["value"], 0)  # the menu stays
        self.ok("track k step 1 pan 0.3")
        self.send("\x7f")  # Backspace with no filter does the same
        self.assertEqual(self.track("k")["locks"][0]["value"], 0)
        self.ok("track k step 1 pan 0.3")
        self.send("0")  # a digit starts a value, nothing happens until Enter
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.3)
        self.send("\x7f")  # Backspace deletes the digit again, a second one is the default
        self.send("\x7f")
        self.assertEqual(self.track("k")["locks"][0]["value"], 0)
        self.send("\x1b[B\x1b[3~")  # on a value that is not set nothing happens
        self.assertEqual(len(self.track("k")["locks"]), 1)

    def test_typing_a_number_in_a_menu_sets_the_value_on_enter(self):
        self.ok("track k step 1 pan 0.3")
        self.send("\r")
        self.send("0.6\r")
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.6)
        self.send("0\r")  # 0 is the value 0
        self.assertEqual(self.track("k")["locks"][0]["value"], 0)
        self.send("-0.25\r")
        self.assertEqual(self.track("k")["locks"][0]["value"], -0.25)
        self.send("pitch")  # letters still filter, and the menu is still open
        self.send("\x1b[B\x1b[A")
        self.assertTrue(self.seen("pitch"))

    def test_enter_on_a_value_makes_it_typeable_and_esc_ends_only_the_typing(self):
        self.ok("track k step 1 pan 0.3")
        self.send("\r")
        self.send("\r")  # Enter: the value is typed now, the menu stays
        self.send("0.6\r")
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.6)
        self.send("\r0.1")
        self.send("\x1b")  # Esc ends the typing, nothing is set
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.6)
        self.send("\r\r")  # Enter, Enter without a number: back to the list
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.6)
        self.send("pitch")  # the menu is still open and filters
        self.assertTrue(self.seen("pitch"))

    def test_typing_a_number_on_an_unset_lock_sets_it(self):
        self.send("\r")  # the first entry is the gain
        self.send("-3\r")
        self.assertEqual([(l["param"], l["value"]) for l in self.track("k")["locks"]], [("gain", -3)])

    def test_left_and_right_change_the_value_in_the_top_menu(self):
        self.ok("track k step 1 pan 0.3")
        self.send("\r")
        self.send("pan")
        self.send("\x1b[C")
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.34)  # 1/50 of the range, like Alt+Up
        self.keys("\x1b[D", 2)
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.26)
        self.send("\x1b[1;2C")  # Shift: round values
        self.assertEqual(self.track("k")["locks"][0]["value"], 0.4)

    def test_the_lock_menu_shows_the_unit_behind_the_value(self):
        self.ok("track k step 1 pitch 3")
        self.screen.clear()
        self.send("\r")
        self.assertTrue(self.seen("= 3st"))

    def test_home_and_end_jump_to_the_first_and_last_step(self):
        self.send("\x1b[F")
        self.send("x")
        self.assertEqual(self.pattern("k")[-1], "x")
        self.send("\x1b[H")
        self.send("o")
        self.assertEqual(self.pattern("k")[0], "o")
        self.send("\x1b[4~")  # the other spelling
        self.send(".")
        self.assertEqual(self.pattern("k")[-1], ".")

    def test_o_sets_a_ghost_note(self):
        self.send("o")
        self.assertEqual(self.pattern("k")[0], "o")

    def test_ghost_lock_values_have_units_and_reset(self):
        self.ok("track k pattern o...")
        self.ok("track k ghost pitch 3")
        self.send("\r")
        self.send("ghost")
        self.send("\x1b[C")
        self.assertTrue(self.seen("+3st"))
        self.send("pitch")
        self.send("\x1b[3~")
        self.assertEqual(self.track("k")["ghost"]["locks"][0]["offset"], 0)

    def test_the_lock_menu_applies_to_the_selected_steps(self):
        self.send(self.CTRL_RIGHT * 2 + "\rpitch\r3\r")
        self.assertEqual([l["step"] for l in self.track("k")["locks"]], [1, 2, 3])

    def test_esc_cancels_the_value_prompt(self):
        self.send("\rpan\r")
        self.send("\x1b")
        time.sleep(0.3)
        self.send("x")
        self.assertEqual(self.track("k")["locks"], [])
        self.assertEqual(self.pattern("k"), "x...............")  # folded again: the key is a command

    def test_enter_on_the_gain_asks_for_a_value(self):
        self.send(self.LEFT_KEY + "\r-6\r")
        self.assertEqual(self.track("k")["gain_db"], -6)

    def open_envelope(self):
        write_wav(os.path.join(self.work, "const.wav"), [0.4] * 24000)  # 500 ms
        self.ok("track k sample const.wav")
        self.send(self.LEFT_KEY * 2 + "\r")
        self.send("envelope")
        self.screen.clear()
        self.send("\r")

    def vcf(self):
        return self.track("k")["vcf"]

    def test_f_switches_to_the_filter_page_and_back(self):
        self.open_envelope()
        self.screen.clear()
        self.send("f")
        self.assertTrue(self.seen("k \u00b7 filter envelope"))
        self.assertTrue(self.seen("type off"))
        self.assertTrue(self.seen("cutoff 2000 Hz"))
        self.assertTrue(self.seen("the filter is off"))
        self.screen.clear()
        self.send("f")
        self.assertTrue(self.seen("k \u00b7 envelope"))

    def test_the_filter_pages_envelope_is_the_filters(self):
        self.open_envelope()
        self.send("f" + self.UP_KEY)
        self.assertEqual((self.vcf()["envelope"]["attack"], self.track("k")["envelope"]["attack"]), (5, 0))
        self.send(self.RIGHT_KEY * 2 + self.DOWN_KEY)
        self.assertEqual(self.vcf()["envelope"]["sustain"], 0.95)
        self.send("\x1b[1;3A")  # Alt+Up: the tension
        self.assertEqual(self.vcf()["envelope"]["decay_tension"], 0)  # (the sustain has none)
        self.send(self.LEFT_KEY + "\x1b[1;3A")
        self.assertEqual(self.vcf()["envelope"]["decay_tension"], 0.1)
        self.send("b")
        self.assertTrue(self.vcf()["envelope"]["bypass"])
        self.assertFalse(self.track("k")["envelope"]["bypass"])
        self.send("b")
        self.assertFalse(self.vcf()["envelope"]["bypass"])

    def test_alt_up_down_change_the_filter_settings_too(self):
        self.open_envelope()
        self.send("f" + self.LEFT_KEY * 4 + "\x1b[1;3A")  # type: off -> lp
        self.assertEqual(self.vcf()["type"], "lp")
        self.send("\x1b[1;3B")
        self.assertEqual(self.vcf()["type"], "off")

    def test_the_filter_settings_follow_the_envelope_values(self):
        self.open_envelope()
        self.send("f" + self.LEFT_KEY * 4)  # left of the attack wraps around to the amount, then res, cutoff, type
        self.send(self.UP_KEY)  # type: off -> lp
        self.assertEqual(self.vcf()["type"], "lp")
        self.keys(self.UP_KEY, 2)
        self.assertEqual(self.vcf()["type"], "bp")
        self.send(self.UP_KEY)
        self.assertEqual(self.vcf()["type"], "bp")  # (the last one)
        self.send(self.DOWN_KEY)
        self.assertEqual(self.vcf()["type"], "hp")
        self.send(self.RIGHT_KEY + self.UP_KEY)
        self.assertAlmostEqual(self.vcf()["cutoff"], 2118.9, delta=0.5)
        self.send("\x1b[1;2A")  # Shift: the next round value
        self.assertEqual(self.vcf()["cutoff"], 3000)
        self.send("\x1b[1;5B")  # Ctrl: fine, 1/48 octave
        self.assertAlmostEqual(self.vcf()["cutoff"], 3000 * 2 ** (-1 / 48), delta=0.5)
        self.send(self.RIGHT_KEY + self.UP_KEY)
        self.assertEqual(self.vcf()["res"], 0.15)
        self.send("\x1b[1;2A")
        self.assertEqual(self.vcf()["res"], 0.25)
        self.send(self.RIGHT_KEY + self.UP_KEY)
        self.assertEqual(self.vcf()["amount"], 0.1)
        self.send("\x1b[1;2A")
        self.assertEqual(self.vcf()["amount"], 1)
        self.send("\x1b[1;5A")
        self.assertEqual(self.vcf()["amount"], 1.01)
        self.assertTrue(self.seen("amount +1.01 oct"))
        self.send(self.RIGHT_KEY)  # and around again: the attack
        self.send(self.UP_KEY)
        self.assertEqual(self.vcf()["envelope"]["attack"], 5)

    def test_tab_walks_through_all_eight_values_on_the_filter_page(self):
        self.open_envelope()
        self.send("f" + "\t" * 5 + self.UP_KEY)  # the 6th: the cutoff
        self.assertGreater(self.vcf()["cutoff"], 2000)
        self.send("\t" * 3 + self.UP_KEY)  # back to the attack
        self.assertEqual(self.vcf()["envelope"]["attack"], 5)

    def test_dragging_a_dot_on_the_filter_page_sets_the_filter_envelope(self):
        self.open_envelope()
        self.send("f")
        self.mouse(0, 16, 7)
        self.mouse(32, 40, 7)
        self.mouse(0, 40, 7, up=True)
        self.assertGreater(self.vcf()["envelope"]["attack"], 0)
        self.assertEqual(self.track("k")["envelope"]["attack"], 0)

    def test_the_name_menu_opens_the_envelope_editor(self):
        self.open_envelope()
        self.assertTrue(self.seen("k \u00b7 envelope"))
        self.assertTrue(self.seen("release 0 ms"))
        self.assertTrue(self.seen("500 ms"))
        self.send("\x1b")
        time.sleep(0.3)
        self.send(self.RIGHT_KEY * 2 + "x")  # the keys drive the cursor again
        self.assertEqual(self.pattern("k")[0], "x")

    def test_a_synth_track_has_no_envelope_entry(self):
        self.ok("track add s synth poly")
        self.screen.clear()
        self.send(self.DOWN_KEY * 2 + self.LEFT_KEY * 2 + "\r")
        self.assertFalse(self.seen("envelope"))

    def test_the_envelope_editor_changes_the_values_with_the_arrows(self):
        self.open_envelope()
        self.send(self.UP_KEY)
        self.assertEqual(self.track("k")["envelope"]["attack"], 5)
        self.send("\x1b[1;2A")  # Shift: the next multiple of 50
        self.assertEqual(self.track("k")["envelope"]["attack"], 50)
        self.send("\x1b[1;5B")  # Ctrl: fine, 1 ms
        self.assertEqual(self.track("k")["envelope"]["attack"], 49)
        self.send(self.RIGHT_KEY + self.UP_KEY)
        self.assertEqual(self.track("k")["envelope"]["decay"], 5)
        self.send(self.RIGHT_KEY + self.DOWN_KEY)
        self.assertEqual(self.track("k")["envelope"]["sustain"], 0.95)
        self.send(self.RIGHT_KEY + self.UP_KEY)
        self.assertEqual(self.track("k")["envelope"]["release"], 5)
        self.ok("undo")  # one key, one undo step
        self.assertEqual(self.track("k")["envelope"]["release"], 0)

    def test_alt_bends_the_selected_stage_but_not_the_sustain(self):
        self.open_envelope()
        self.send("\x1b[1;3A")  # Alt+Up on the attack
        self.assertEqual(self.track("k")["envelope"]["attack_tension"], 0.1)
        self.send("\x1b[1;4A")  # Alt+Shift+Up: the next multiple of 0.5
        self.assertEqual(self.track("k")["envelope"]["attack_tension"], 0.5)
        self.send("\x1b[1;4B")
        self.assertEqual(self.track("k")["envelope"]["attack_tension"], 0)
        self.send("\x1b[1;4B")
        self.assertEqual(self.track("k")["envelope"]["attack_tension"], -0.5)
        self.send("\x1b[1;7A")  # Ctrl+Alt+Up: 0.01
        self.assertEqual(self.track("k")["envelope"]["attack_tension"], -0.49)
        self.send(self.RIGHT_KEY * 2 + "\x1b[1;3A")  # the sustain has none
        e = self.track("k")["envelope"]
        self.assertEqual((e["decay_tension"], e["release_tension"]), (0, 0))

    def test_alt_dragging_a_dot_bends_its_stage(self):
        self.open_envelope()
        self.mouse(8, 16, 7)  # Alt held: the attack dot
        self.mouse(40, 16, 5)  # two rows up
        self.mouse(8, 16, 5, up=True)
        e = self.track("k")["envelope"]
        self.assertEqual(e["attack"], 0)  # it did not move
        self.assertEqual(e["attack_tension"], 0.3)

    def test_the_release_stays_visible_with_tensions_set(self):
        self.ok("track k attack 10 ; track k decay 20 ; track k release 30")
        self.ok("track k tension attack 0.5 ; track k tension decay -0.5 ; track k tension release 0.5")
        self.open_envelope()
        self.assertTrue(self.seen("release 30 ms"))
        self.assertTrue(self.seen("bend 0.5"))

    def test_alt_left_right_moves_the_dots_sideways(self):
        self.open_envelope()
        self.send("\x1b[1;3C")  # Alt+Right: the attack dot later
        self.assertEqual(self.track("k")["envelope"]["attack"], 5)
        self.send("\x1b[1;4C")  # with Shift: the next multiple of 50
        self.assertEqual(self.track("k")["envelope"]["attack"], 50)
        self.send("\x1b[1;3D")
        self.assertEqual(self.track("k")["envelope"]["attack"], 45)
        self.send(self.RIGHT_KEY * 3 + "\x1b[1;3D")  # the release dot sits at its end: left = longer
        self.assertEqual(self.track("k")["envelope"]["release"], 5)

    def test_b_bypasses_the_envelope_in_the_editor(self):
        self.open_envelope()
        self.send("b")
        self.assertTrue(self.track("k")["envelope"]["bypass"])
        self.assertTrue(self.seen("bypassed"))
        self.send("b")
        self.assertFalse(self.track("k")["envelope"]["bypass"])

    def test_dragging_a_dot_of_the_envelope_sets_it_in_one_step(self):
        self.open_envelope()
        # the curve starts at column 16, row 7 (1-based) and is 70 cells wide for the 500 ms of the sample
        self.mouse(0, 16, 7)  # the attack dot sits at the top left
        self.mouse(32, 30, 7)
        self.mouse(32, 51, 7)
        self.mouse(0, 51, 7, up=True)
        self.assertAlmostEqual(self.track("k")["envelope"]["attack"], 254, delta=8)
        self.ok("undo")
        self.assertEqual(self.track("k")["envelope"]["attack"], 0)

    def test_enter_on_the_name_opens_the_sample_menu(self):
        self.screen.clear()
        self.send(self.LEFT_KEY * 2 + "\r")
        self.assertTrue(self.seen("k \u00b7 sample"))
        self.send("\x1b")
        time.sleep(0.3)

    def test_m_and_s_mute_and_solo_the_track(self):
        self.send(self.LEFT_KEY * 2 + "m")
        self.assertTrue(self.track("k")["mute"])
        self.send("m")
        self.assertFalse(self.track("k")["mute"])
        self.send("s")
        self.assertTrue(self.track("k")["solo"])

    def test_m_and_s_on_an_effect_bypass_and_solo_it(self):
        self.ok("track k fx add filter ; track k fx add delay ; track k fx add drive")
        self.send(self.RIGHT_KEY * 16)  # behind the last step: the first effect
        bypassed = lambda: [f["bypass"] for f in self.track("k")["fx"]]
        self.send("m")
        self.assertEqual(bypassed(), [True, False, False])
        self.assertFalse(self.track("k")["mute"])  # (not the track)
        self.send("m")
        self.assertEqual(bypassed(), [False, False, False])
        self.send(self.RIGHT_KEY + "s")  # solo the delay: the others are bypassed
        self.assertEqual(bypassed(), [True, False, True])
        self.send("s")  # again: they come back
        self.assertEqual(bypassed(), [False, False, False])
        self.assertFalse(self.track("k")["solo"])

    def test_a_long_lfo_name_is_shortened_in_the_middle(self):
        self.ok("lfo add sc_kick_lead sawdown 1/8 ; lfo add sc_kick_bass sawdown 1/8")
        self.send("")  # (a frame with them)
        self.assertTrue(self.seen("sc_k…ead"))
        self.assertTrue(self.seen("sc_k…ass"))
        self.assertFalse(self.seen("sc_kick_lead"))

    def test_alt_left_right_move_an_effect_in_its_chain(self):
        self.ok("track k fx add filter ; track k fx add delay ; track k fx add drive")
        order = lambda: [f["plugin"] for f in self.track("k")["fx"]]
        self.send(self.RIGHT_KEY * 16)  # the first effect
        self.send("\x1b[1;3C")
        self.assertEqual(order(), ["delay", "filter", "drive"])
        self.send("\x1b[1;3C")  # the cursor went along
        self.assertEqual(order(), ["delay", "drive", "filter"])
        self.send("\x1b[1;3C")  # at the end
        self.assertEqual(order(), ["delay", "drive", "filter"])
        self.send("\x1b[1;3D\x1b[1;3D")
        self.assertEqual(order(), ["filter", "delay", "drive"])

    def test_the_instrument_of_a_synth_stays_first(self):
        self.ok("track add s synth poly ; track s fx add filter")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY * 16 + "\x1b[1;3C")  # the instrument
        self.assertEqual([f["plugin"] for f in self.track("s")["fx"]], ["poly", "filter"])
        self.send(self.RIGHT_KEY + "\x1b[1;3D")  # the filter cannot go in front of it
        self.assertEqual([f["plugin"] for f in self.track("s")["fx"]], ["poly", "filter"])

    def test_the_header_cells_ask_for_tempo_and_length(self):
        self.send(self.UP_KEY + self.RIGHT_KEY + "\r100\r")
        self.assertEqual(self.status()["bpm"], 100)
        self.send(self.RIGHT_KEY + "\r2\r")
        self.assertEqual(self.status()["loop_bars"], 2)

    def test_the_header_opens_the_pattern_menu(self):
        self.screen.clear()
        self.send(self.UP_KEY + "\r")
        self.assertTrue(self.seen("+ new pattern"))
        self.send("2 b\r")
        self.assertEqual(self.status()["pattern"], 2)

    def test_effects_are_cells_too(self):
        self.ok("track k fx add filter")
        self.send(self.RIGHT_KEY * 16)  # 15 steps further is the last one, the next cell is the first effect
        self.send("\x1b[3~")
        self.assertEqual(self.track("k")["fx"], [])

    def test_the_gain_snaps_with_shift_and_moves_finely_with_ctrl_alt(self):
        self.ok("track k gain -3.5")
        self.send(self.LEFT_KEY)  # the gain
        self.send("\x1b[1;4A")
        self.assertEqual(self.track("k")["gain_db"], 0)
        self.send("\x1b[1;4B")
        self.assertEqual(self.track("k")["gain_db"], -5)
        self.send("\x1b[1;7B")
        self.assertEqual(self.track("k")["gain_db"], -5.1)

    def test_ctrl_arrows_still_select(self):
        self.send(self.LEFT_KEY + "\x1b[1;5C")
        self.assertEqual(self.track("k")["gain_db"], 0)
        self.assertEqual(self.status()["bpm"], 120)

    def test_the_cursor_cell_is_not_dim(self):
        self.send(self.LEFT_KEY)  # the gain is dim
        self.assertTrue(self.seen("\x1b[27;38;2;"))
        self.assertFalse(self.seen("\x1b[2;27;38;2;"))

    def test_alt_up_down_changes_tempo_length_and_pattern(self):
        self.send(self.UP_KEY + self.RIGHT_KEY + self.ALT_UP)
        self.assertEqual(self.status()["bpm"], 121)
        self.keys(self.ALT_DOWN, 2)
        self.assertEqual(self.status()["bpm"], 119)
        self.send("\x1b[1;4A")  # Alt+Shift: the next multiple of 10
        self.assertEqual(self.status()["bpm"], 120)
        self.send("\x1b[1;4B")
        self.assertEqual(self.status()["bpm"], 110)
        self.send("\x1b[1;7A")  # Ctrl+Alt: fine, 0.1
        self.assertEqual(self.status()["bpm"], 110.1)
        self.send("\x1b[1;4A")  # round again, never 120.1
        self.assertEqual(self.status()["bpm"], 120)
        self.send(self.RIGHT_KEY + self.ALT_UP)
        self.assertEqual(self.status()["loop_bars"], 2)
        self.send(self.ALT_DOWN)
        self.assertEqual(self.status()["loop_bars"], 1)
        self.send(self.LEFT_KEY * 2 + self.ALT_UP)
        self.assertEqual(self.status()["pattern"], 2)
        self.send(self.ALT_UP)  # there is no third pattern
        self.assertEqual(self.status()["pattern"], 2)

    def test_alt_up_down_changes_the_gain(self):
        self.send(self.LEFT_KEY + self.ALT_DOWN)
        self.assertEqual(self.track("k")["gain_db"], -0.5)
        self.keys(self.ALT_UP, 2)
        self.assertEqual(self.track("k")["gain_db"], 0.5)

    def test_alt_up_down_on_a_midi_track_changes_the_channel(self):
        self.ok("track add m midi 3")
        self.send(self.DOWN_KEY * 2 + self.LEFT_KEY * 2 + self.ALT_UP)
        self.assertEqual(self.track("m")["channel"], 4)

    def test_alt_up_down_does_not_touch_synths_and_effects(self):
        self.ok("track add s synth poly ; track k fx add filter")
        before = self.ok("status json")
        self.send(self.DOWN_KEY * 2 + self.LEFT_KEY * 2 + self.ALT_UP)  # the synth's name
        self.send(self.UP_KEY * 2 + self.RIGHT_KEY * 16 + self.ALT_UP)  # an effect
        self.assertEqual(self.ok("status json"), before)

    def test_space_plays_and_pauses(self):
        self.send(" ")
        self.assertTrue(self.status()["playing"])
        time.sleep(0.3)
        self.send(" ")
        s = self.status()
        self.assertFalse(s["playing"])
        self.assertGreater(s["position"], 0)

    def test_ctrl_space_plays_from_the_start(self):
        self.send(" ")
        time.sleep(0.3)
        self.send("\0")
        self.assertTrue(self.status()["playing"])
        self.assertLess(self.status()["position"], 0.3 * 120 / 60 * 4)  # restarted, not carried on

    def test_ctrl_space_in_the_song_view_plays_from_the_loop_start(self):
        self.send("\x1bOQ")
        self.send("\0")
        self.assertTrue(self.status()["playing"])

    def test_enter_on_an_lfo_row_opens_its_menu_with_submenus(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + "\r")  # the LFO row sits between the tracks and the master
        self.assertTrue(self.seen("lfo w"))
        self.send("shape\r")
        self.send("tri\r")
        self.assertEqual(self.status()["lfos"][0]["shape"], "tri")
        self.send("\r")
        self.send("rate\r")
        self.send("1/8\r")
        self.assertEqual(self.status()["lfos"][0]["rate"], "1/8")

    def test_the_lfo_menu_removes_a_route_with_del_and_the_lfo(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + "\r")
        self.send("gain")
        self.send("\x1b[3~")
        self.assertEqual(self.status()["lfos"][0]["routes"], [])
        self.send("\r")
        self.send("remove\r")
        self.assertEqual(self.status()["lfos"], [])

    def test_ctrl_shift_arrows_select_blocks_of_sixteen_and_up_down_one_row(self):
        self.send("\x1b[1;6C")  # Ctrl+Shift+Right: steps 1-16
        self.send("\x1b[1;6B")  # Ctrl+Shift+Down: one row more, not a jump
        self.send("2")
        self.assertEqual(self.pattern("k"), "2" * 16)
        self.assertEqual(self.pattern("h"), "2" * 16)

    def test_alt_up_down_steps_the_other_lfo_values(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")
        self.send("polarity")
        self.send(self.ALT_UP)
        self.assertEqual(self.status()["lfos"][0]["polarity"], "uni")
        self.send("\x7f" * 8)
        self.send("reset")
        self.send(self.ALT_UP)
        self.assertTrue(self.status()["lfos"][0]["reset"])
        self.send("\x7f" * 5)
        self.send("trigger")
        self.send(self.ALT_UP)
        self.assertEqual(self.status()["lfos"][0]["trigger"], "k")

    def test_shift_up_down_jump_between_the_sections(self):
        self.ok("track add free f click.wav ................ ; lfo add w")  # rows: header, k h, free f, lfo w, master
        self.send("\x1b[1;2B" + "x")  # the free section
        self.assertEqual(self.pattern("f")[0], "x")
        self.send("\x1b[1;2B")  # the LFOs, then the master
        self.send("\x1b[1;2B")
        self.keys("\x1b[1;2A", 3)  # back to the free section, and to the start of the tracks (on the name)
        self.send(self.RIGHT_KEY * 2 + "x")
        self.assertEqual(self.pattern("k")[0], "x")
        self.assertEqual(self.pattern("h"), "")

    def test_the_lfo_row_has_cells_with_their_own_menus(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")  # shape and rate
        self.assertTrue(self.seen("phase"))
        self.assertFalse(self.seen("remove"))
        self.send("\x1b")
        time.sleep(0.3)
        self.screen.clear()
        self.send(self.RIGHT_KEY + "\r")  # the routes
        self.assertTrue(self.seen("w \u00b7 routes"))
        self.assertTrue(self.seen("+ route"))

    def test_clicking_the_empty_space_in_an_lfo_row_does_nothing(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.screen.clear()
        self.click_at(90, 8)  # behind the routes
        self.click_at(30, 8)  # between the meter and the routes
        self.click_at(8, 8)  # between the name and the shape
        self.assertFalse(self.seen("routes"))
        self.assertFalse(self.seen("phase"))
        self.click_at(37, 8)  # on the routes
        self.assertTrue(self.seen("w \u00b7 routes"))

    def test_alt_up_down_in_a_menu_changes_the_value_and_keeps_the_menu(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")
        self.send("phase")
        self.keys(self.ALT_UP, 2)
        self.assertEqual(self.status()["lfos"][0]["phase"], 2)
        self.send("\x1b[1;4A")  # with Shift: the next multiple of 10
        self.assertEqual(self.status()["lfos"][0]["phase"], 10)
        self.send("\x15")  # (the filter is still there)
        self.send("\x1b[1;3B")
        self.assertEqual(self.status()["lfos"][0]["phase"], 9)
        self.send("\x1b[1;7A")  # Ctrl+Alt: 0.1
        self.assertEqual(self.status()["lfos"][0]["phase"], 9.1)

    def test_alt_up_down_steps_the_rate_and_the_route_amount(self):
        self.ok("lfo add w sine 1/8 ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")
        self.send("rate")
        self.send(self.ALT_UP)  # faster: 1/16
        self.assertEqual(self.status()["lfos"][0]["rate"], "1/16")
        self.send("\x1b")
        time.sleep(0.3)
        self.send(self.RIGHT_KEY + "\r")
        self.send("gain")
        self.send(self.ALT_UP)
        self.assertAlmostEqual(self.status()["lfos"][0]["routes"][0]["amount"], 3.15)

    def test_left_and_right_walk_through_the_menus(self):
        self.ok("lfo add w")
        self.send(self.DOWN_KEY * 2 + "\r")
        self.send("shape")
        self.send(self.RIGHT_KEY)  # into the submenu
        self.assertTrue(self.seen("w \u00b7 shape"))
        self.send(self.LEFT_KEY)  # back
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("lfo w"))
        self.send(self.LEFT_KEY)  # closes the top menu
        self.send("x")  # the keys drive the cursor again
        self.assertEqual(self.status()["lfos"][0]["shape"], "sine")

    def test_the_name_menu_switches_a_track_to_free(self):
        self.send(self.LEFT_KEY * 2 + "\r")
        self.send("free\r")
        self.assertTrue(self.track("k")["free"])

    def test_the_song_view_explains_the_bar_under_the_cursor(self):
        self.send("\x1bOQ")
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("bar 1"))

    def test_the_cursor_reaches_later_bars(self):
        self.ok("loop 2")
        self.send(self.RIGHT_KEY * 17 + "x")
        self.assertEqual(self.pattern("k").replace(".", ""), "x")
        self.assertEqual(self.pattern("k").find("x"), 17)

    def test_the_master_row_has_a_gain(self):
        self.send(self.DOWN_KEY * 3 + "\r-3\r")
        self.assertEqual(self.status()["master"]["gain_db"], -3)

    def test_song_view_cursor_sets_and_clears_bars(self):
        self.send("\x1bOQ")
        self.send("x")
        self.assertEqual(self.status()["song"], [1])
        self.send(self.RIGHT_KEY + self.DOWN_KEY + "x")  # row 2 = pattern b
        self.assertEqual(self.status()["song"], [1, 2])
        self.send(self.CTRL_RIGHT * 2 + "x")  # the cursor bar is empty: b is set in bars 2-4
        self.assertEqual(self.status()["song"], [1, 2, 2, 2])
        self.send("\x7f")
        self.assertEqual(self.status()["song"], [1])

    def test_song_view_selection_sets_several_bars(self):
        self.send("\x1bOQ")
        self.send(self.CTRL_RIGHT * 3 + "x")
        self.assertEqual(self.status()["song"], [1, 1, 1, 1])
        self.send("\x7f")
        self.assertEqual(self.status()["song"], [])

    def test_song_view_cursor_scrolls_the_bars(self):
        self.send("\x1bOQ")
        self.send(self.RIGHT_KEY * 30 + "x")
        self.assertEqual(self.status()["song"].index(1), 30)
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("31"))

    # ---- repeats as braille, the info area

    def cells(self, pattern):
        self.ok(f"track k pattern {pattern}")
        self.screen.clear()
        self.send("")

    def test_the_repeat_count_picks_a_symbol_finer_rasters_first_then_diamonds(self):
        ladder = "▚⣒⢕░▒◇◈◆❖"
        for counts, want in (((2,), 0), ((3,), 1), ((4,), 2), ((5, 6), 3), ((7, 8), 4), ((9, 12), 5), ((13, 16), 6), ((17, 32), 7), ((33, 128), 8)):
            for n in counts:
                self.cells(f"x[{n}]" + "." * 15)
                text = bytes(self.screen).decode(errors="replace")
                self.assertIn(ladder[want], text, n)
                self.assertFalse(any(g in text for g in ladder if g != ladder[want]), n)

    def test_a_repeated_step_has_dark_dots_on_the_colour_of_a_normal_step(self):
        self.cells(".x[4]..............")
        self.assertTrue(self.seen("\x1b[30;48;5;44m"))  # x: 0.75
        self.ok("track k pattern .x[4]{50%}..............")
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("\x1b[30;48;5;164m"))  # a condition: magenta, like a normal step
        self.assertFalse(self.seen(";48;5;26"))

    def test_the_playhead_makes_a_repeated_step_lighter_not_black(self):
        self.ok("track k pattern x[4]..............." + " ; play")
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("\x1b[30;48;2;"))  # the cell lighter than 48;5;44, the playhead is on step 1 at the start

    def test_steps_are_cyan_conditions_magenta_locks_yellow_and_both_red(self):
        self.ok("track k pattern .x.x{50%}.x.x{50%}............")
        self.ok("track k step 6 gain -3 ; track k step 8 gain -3")
        self.screen.clear()
        self.send("")
        for sgr, what in (("36", "a normal step"), ("35", "a condition"), ("33", "a lock"), ("31", "a condition and a lock")):
            self.assertTrue(self.seen(f"\x1b[{sgr}m\u2586"), what)
        self.assertFalse(self.seen("\x1b[4;"), "no underline")

    def test_a_locked_repeat_has_a_yellow_cell(self):
        self.ok("track k pattern .x[4]............. ; track k step 2 gain -3")
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("\x1b[30;48;5;178m"))

    def test_a_higher_velocity_is_a_brighter_cell(self):
        self.cells(".X[4]x[4]4[4]1[4]..........")
        for bg in ("51", "44", "37", "30"):
            self.assertTrue(self.seen(f"\x1b[30;48;5;{bg}m"), bg)

    def test_without_repeats_the_velocity_is_a_block(self):
        self.cells("X...............")
        self.assertTrue(self.seen("\u2588"))
        self.assertFalse(self.seen("\u25c7"))

    def test_the_info_area_explains_the_step_under_the_cursor(self):
        self.ok("track k pattern X:c3,e3(2)~10{50%}[4]{25%}...........")
        self.screen.clear()
        self.send("")
        for text in ("accent", "note(s) of the hit", "length", "10% of a 16th later", "plays with a chance of 50%", "4 hits within the step", "the repeats: plays with a chance of 25%"):
            self.assertTrue(self.seen(text), text)

    def test_the_info_area_lists_the_locks(self):
        self.ok("track k step 1 pan 0.3 {20%}")
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("lock pan = 0.3 {20%}"))

    def test_the_info_area_follows_the_cursor(self):
        self.screen.clear()
        self.send(self.LEFT_KEY * 2)
        self.assertTrue(self.seen("Enter: choose the sample"))
        self.screen.clear()
        self.send(self.UP_KEY)
        self.assertTrue(self.seen("Enter: all patterns"))

    def test_the_info_area_is_gone_with_the_console_open(self):
        self.fold()
        self.screen.clear()
        self.send("")
        self.assertFalse(self.seen("Enter: choose"))

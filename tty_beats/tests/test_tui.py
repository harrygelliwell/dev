"""The TUI over a pty: keys and the mouse become ordinary commands.

tbd runs in a terminal of 100x30 here. Screen layout (1-based rows and columns, as in mouse reports):
pattern view: row 2 pattern tabs, row 4 = first track, step cells from column 35 (a beat is 5 columns wide
when all bars fit); song view: row 5 = first pattern, bar cells from column 19, 4 columns per bar.
"""
import fcntl
import os
import pty
import struct
import subprocess
import termios
import threading
import time

from tbtest import TbTest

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
        time.sleep(0.15)  # a few frames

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

    def seen(self, text):
        return text.encode() in bytes(self.screen)

    def menu(self, x, y):
        self.screen.clear()
        self.click_at(x, y)

    def test_the_track_name_opens_the_sample_menu(self):
        self.menu(5, 4)
        self.assertTrue(self.seen("k · sample"))
        self.assertTrue(self.seen("kick808"))
        self.assertFalse(self.seen("kick808.wav"))  # unambiguous: no extension
        self.assertTrue(self.seen("type to filter"))

    def test_typing_filters_and_enter_chooses(self):
        self.menu(5, 4)
        self.send("kick8")
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "kick808.wav")

    def test_arrows_move_the_selection(self):
        self.menu(5, 4)
        self.send("kick")
        self.send("\x1b[B")
        self.send("\x1b[B")
        self.send("\r")
        self.assertEqual(self.track("k")["sample"], "kick909.wav")  # kick.wav, kick808.wav, kick909.wav

    def test_backspace_widens_the_filter(self):
        self.menu(5, 4)
        self.send("kick9\x7f\x7f\x7f\r")  # "ki" still matches kick.wav first
        self.assertEqual(self.track("k")["sample"], "kick.wav")

    def test_click_on_an_item_chooses_it(self):
        self.menu(5, 4)  # the menu opens below the click: items from row 7
        self.click_at(9, 8)
        self.assertEqual(self.track("k")["sample"], "bass_c2.wav")  # the second sample

    def test_hover_selects(self):
        self.menu(5, 4)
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
        self.send("\x1b")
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

    def test_a_synths_instrument_is_changed_not_removed(self):
        self.ok("track add s synth poly ; track s fx add filter")
        self.click_at(58, 6)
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

    def test_the_console_is_folded_at_the_start_and_the_caret_opens_it(self):
        self.send("tempo\r")  # Enter opens the lock menu instead of running a command
        self.send("\x1b")
        time.sleep(0.3)
        self.assertEqual(self.status()["bpm"], 120)
        self.fold()
        self.send("tempo 90\r")
        self.assertEqual(self.status()["bpm"], 90)
        self.fold()
        self.send(" ")  # folded again: the keys drive the cursor
        self.assertEqual(self.pattern("k"), "x...............")

    def test_a_folded_console_still_shows_the_last_message(self):
        self.ok("track k pattern x...")
        self.screen.clear()
        self.send(" ")
        self.assertTrue(self.seen("k step 1.1.1 = ."))

    def test_space_toggles_the_step_under_the_cursor(self):
        self.send(" ")
        self.assertEqual(self.pattern(), "x...............")  # the cursor starts on the first step of the first track
        self.send(" ")
        self.assertEqual(self.pattern(), "................")

    def test_arrows_move_the_cursor_over_steps_and_tracks(self):
        self.send(self.RIGHT_KEY * 2 + " " + self.DOWN_KEY + " ")
        self.assertEqual(self.pattern("k"), "..x.............")
        self.assertEqual(self.pattern("h"), "..x.............")
        self.send(self.UP_KEY + self.LEFT_KEY + " ")
        self.assertEqual(self.pattern("k"), ".xx.............")

    def test_shift_arrows_select_a_rectangle(self):
        self.send(self.CTRL_RIGHT * 3 + self.CTRL_DOWN + " ")
        self.assertEqual(self.pattern("k"), "xxxx............")
        self.assertEqual(self.pattern("h"), "xxxx............")
        self.ok("undo")  # one line, one undo step
        self.assertEqual(self.pattern("k"), "")

    def test_space_on_a_selection_clears_it_when_the_cursor_step_is_set(self):
        self.ok("track k pattern xxxx............")
        self.send(self.CTRL_RIGHT * 3 + " ")
        self.assertEqual(self.pattern("k"), "................")

    def test_a_move_without_shift_drops_the_selection(self):
        self.send(self.CTRL_RIGHT * 2 + self.RIGHT_KEY + " ")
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

    def test_shift_arrows_jump_by_eight_steps(self):
        self.send(self.SHIFT_RIGHT + " ")
        self.assertEqual(self.pattern("k"), "........x.......")
        self.send("\x1b[1;2D" + " ")  # back to the start of the first block
        self.assertEqual(self.pattern("k"), "x.......x.......")

    def test_ctrl_shift_selects_far(self):
        self.send("\x1b[1;6C" + " ")  # a whole block: steps 1-8
        self.assertEqual(self.pattern("k"), "xxxxxxxx........")

    def test_enter_on_a_step_opens_the_lock_menu(self):
        self.screen.clear()
        self.send("\r")
        self.assertTrue(self.seen("locks"))
        self.assertTrue(self.seen("pan"))
        self.send("pan\r")  # the console opens for the value
        self.assertTrue(self.seen("track 1 step 1 pan "))
        self.send("-0.5\r")
        self.assertEqual(self.track("k")["locks"], [{"step": 1, "param": "pan", "value": -0.5, "cond": ""}])
        self.send(" ")  # the console is folded again
        self.assertEqual(self.pattern("k"), "x...............")

    def test_a_set_lock_is_marked_and_del_removes_it(self):
        self.ok("track k step 1 pan 0.3")
        self.screen.clear()
        self.send("\r")
        self.assertTrue(self.seen("\u25cf pan"))
        self.send("\x1b[3~")
        self.assertEqual(self.track("k")["locks"], [])

    def test_the_lock_menu_applies_to_the_selected_steps(self):
        self.send(self.CTRL_RIGHT * 2 + "\rpitch\r3\r")
        self.assertEqual([l["step"] for l in self.track("k")["locks"]], [1, 2, 3])

    def test_esc_cancels_the_value_prompt(self):
        self.send("\rpan\r")
        self.send("\x1b")
        time.sleep(0.3)
        self.send(" ")
        self.assertEqual(self.track("k")["locks"], [])
        self.assertEqual(self.pattern("k"), "x...............")  # folded again: the key is a command

    def test_enter_on_the_gain_asks_for_a_value(self):
        self.send(self.LEFT_KEY + "\r-6\r")
        self.assertEqual(self.track("k")["gain_db"], -6)

    def test_enter_on_the_name_opens_the_sample_menu(self):
        self.screen.clear()
        self.send(self.LEFT_KEY * 2 + "\r")
        self.assertTrue(self.seen("k \u00b7 sample"))
        self.send("\x1b")
        time.sleep(0.3)

    def test_space_on_the_name_mutes(self):
        self.send(self.LEFT_KEY * 2 + " ")
        self.assertTrue(self.track("k")["mute"])
        self.send(" ")
        self.assertFalse(self.track("k")["mute"])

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
        self.send(self.RIGHT_KEY * 16 + " ")  # 15 steps further is the last one, the next cell is the first effect
        self.assertTrue(self.track("k")["fx"][0]["bypass"])
        self.send(" ")
        self.assertFalse(self.track("k")["fx"][0]["bypass"])
        self.send("\x1b[3~")
        self.assertEqual(self.track("k")["fx"], [])

    def test_alt_up_down_changes_tempo_length_and_pattern(self):
        self.send(self.UP_KEY + self.RIGHT_KEY + self.ALT_UP)
        self.assertEqual(self.status()["bpm"], 121)
        self.keys(self.ALT_DOWN, 2)
        self.assertEqual(self.status()["bpm"], 119)
        self.send("\x1b[1;4A")  # Alt+Shift: by 10
        self.assertEqual(self.status()["bpm"], 129)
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

    def test_ctrl_space_plays_from_the_start_and_stops(self):
        self.send("\0")
        self.assertTrue(self.status()["playing"])
        self.send("\0")
        self.assertFalse(self.status()["playing"])

    def test_ctrl_space_in_the_song_view_pauses_where_it_is(self):
        self.send("\x1bOQ")
        self.send("\0")
        self.assertTrue(self.status()["playing"])
        time.sleep(0.3)
        self.send("\0")
        s = self.status()
        self.assertFalse(s["playing"])
        self.assertGreater(s["position"], 0)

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

    def test_ctrl_shift_arrows_select_blocks_of_eight_and_up_down_one_row(self):
        self.send("\x1b[1;6C")  # Ctrl+Shift+Right: steps 1-8
        self.send("\x1b[1;6B")  # Ctrl+Shift+Down: one row more, not a jump
        self.send("2")
        self.assertEqual(self.pattern("k"), "22222222........")
        self.assertEqual(self.pattern("h"), "22222222........")

    def test_alt_up_down_steps_the_other_lfo_values(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")
        self.send("polarity")
        self.send(self.ALT_UP)
        self.assertEqual(self.status()["lfos"][0]["polarity"], "uni")
        self.send("\x15")
        self.send("reset")
        self.send(self.ALT_UP)
        self.assertTrue(self.status()["lfos"][0]["reset"])
        self.send("\x15")
        self.send("trigger")
        self.send(self.ALT_UP)
        self.assertEqual(self.status()["lfos"][0]["trigger"], "k")

    def test_shift_up_down_jump_between_the_sections(self):
        self.ok("track add free f click.wav ................ ; lfo add w")  # rows: header, k h, free f, lfo w, master
        self.send("\x1b[1;2B" + " ")  # the free section
        self.assertEqual(self.pattern("f")[0], "x")
        self.send("\x1b[1;2B")  # the LFOs, then the master
        self.send("\x1b[1;2B")
        self.keys("\x1b[1;2A", 3)  # back to the free section, and to the start of the tracks (on the name)
        self.send(self.RIGHT_KEY * 2 + " ")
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

    def test_alt_up_down_in_a_menu_changes_the_value_and_keeps_the_menu(self):
        self.ok("lfo add w ; lfo w to k gain 3")
        self.send(self.DOWN_KEY * 2 + self.RIGHT_KEY + "\r")
        self.send("phase")
        self.keys(self.ALT_UP, 2)
        self.assertEqual(self.status()["lfos"][0]["phase"], 2)
        self.send("\x1b[1;4A")  # with Shift: 10
        self.assertEqual(self.status()["lfos"][0]["phase"], 12)
        self.send("\x15")  # (the filter is still there)
        self.send("\x1b[1;3B")
        self.assertEqual(self.status()["lfos"][0]["phase"], 11)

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
        self.send(" ")  # the keys drive the cursor again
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
        self.send(self.RIGHT_KEY * 17 + " ")
        self.assertEqual(self.pattern("k").replace(".", ""), "x")
        self.assertEqual(self.pattern("k").find("x"), 17)

    def test_the_master_row_has_a_gain(self):
        self.send(self.DOWN_KEY * 3 + "\r-3\r")
        self.assertEqual(self.status()["master"]["gain_db"], -3)

    def test_song_view_cursor_sets_and_clears_bars(self):
        self.send("\x1bOQ")
        self.send(" ")
        self.assertEqual(self.status()["song"], [1])
        self.send(self.RIGHT_KEY + self.DOWN_KEY + " ")  # row 2 = pattern b
        self.assertEqual(self.status()["song"], [1, 2])
        self.send(self.CTRL_RIGHT * 2 + " ")  # the cursor bar is empty: b is set in bars 2-4
        self.assertEqual(self.status()["song"], [1, 2, 2, 2])
        self.send("\x7f")
        self.assertEqual(self.status()["song"], [1])

    def test_song_view_selection_sets_several_bars(self):
        self.send("\x1bOQ")
        self.send(self.CTRL_RIGHT * 3 + " ")
        self.assertEqual(self.status()["song"], [1, 1, 1, 1])
        self.send("\x7f")
        self.assertEqual(self.status()["song"], [])

    def test_song_view_cursor_scrolls_the_bars(self):
        self.send("\x1bOQ")
        self.send(self.RIGHT_KEY * 30 + " ")
        self.assertEqual(self.status()["song"].index(1), 30)
        self.screen.clear()
        self.send("")
        self.assertTrue(self.seen("31"))

    # ---- repeats as braille, the info area

    def cells(self, pattern):
        self.ok(f"track k pattern {pattern}")
        self.screen.clear()
        self.send("")

    def test_repeats_are_braille_dots_from_the_bottom_up_denser_when_faster(self):
        self.cells("X[2]X[3]X[4]X[8]x[2]............")
        for glyph in ("\u2847", "\u286a", "\u28d7", "\u28ff", "\u2846"):  # left column, zigzag, ladder, solid; x is a step lower
            self.assertTrue(self.seen(glyph), glyph)

    def test_without_repeats_the_velocity_is_a_block(self):
        self.cells("X...............")
        self.assertTrue(self.seen("\u2588"))
        self.assertFalse(self.seen("\u2847"))

    def test_the_repeat_colour_gets_hotter_with_speed(self):
        self.cells("....x[2]x[4]x[8]x[16]........")
        for sgr in ("33", "38;5;208", "31", "1;31"):
            self.assertTrue(self.seen("\x1b[" + sgr + ";48;5;26") or self.seen(";" + sgr + ";48;5;26"), sgr)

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

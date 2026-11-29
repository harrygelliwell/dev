"""Test harness: a private offline tbd in a sandbox project root, driven over its socket like `tb` does.

Every test gets a fresh daemon. Audio is checked by rendering to a WAV and looking at the
samples, using synthetic test samples (a click or a constant block) so levels and timing are exact.
"""
import array
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import wave

ROOT = os.environ.get("TB_ROOT") or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SR = 48000


def step_frames(bpm=120):
    return SR * 60 / bpm / 4  # one 16th


def db(x):
    return -200 if x <= 0 else 20 * math.log10(x)


# ---------------------------------------------------------------- audio files

class Wav:
    """A rendered 24-bit stereo WAV as float lists L and R."""

    def __init__(self, path):
        with open(path, "rb") as f:
            data = f.read()
        assert data[:4] == b"RIFF" and data[8:12] == b"WAVE", "not a WAV file"
        pos, fmt, pcm = 12, None, None
        while pos + 8 <= len(data):
            tag, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
            body = data[pos + 8:pos + 8 + size]
            if tag == b"fmt ":
                fmt = struct.unpack("<HHIIHH", body[:16])
            elif tag == b"data":
                pcm = body
            pos += 8 + size + (size & 1)
        self.format, self.channels, self.rate, _, _, self.bits = fmt
        assert self.bits == 24 and self.channels == 2
        n = len(pcm) // 3
        raw = bytearray(4 * n)  # sign-extend by placing the 24 bits in the top of an int32
        raw[1::4], raw[2::4], raw[3::4] = pcm[0::3], pcm[1::3], pcm[2::3]
        ints = array.array("i")
        ints.frombytes(bytes(raw))
        vals = [v / 2147483648.0 for v in ints]
        self.L, self.R = vals[0::2], vals[1::2]
        self.n = len(self.L)

    def peak(self):
        return max(max(map(abs, self.L), default=0), max(map(abs, self.R), default=0))

    def mean(self, a, b, ch="L"):
        """Mean |x| over frames [a, b)."""
        x = {"L": self.L, "R": self.R}[ch][int(a):int(b)]
        return sum(map(abs, x)) / max(1, len(x))

    def level(self, a, b):
        return max(self.mean(a, b, "L"), self.mean(a, b, "R"))

    def active(self, thresh=0.01):
        return [i for i, (a, b) in enumerate(zip(self.L, self.R)) if abs(a) > thresh or abs(b) > thresh]

    def onsets(self, quiet=100, thresh=0.01):
        """Frames where sound starts after at least `quiet` silent frames."""
        out, last = [], -10 ** 9
        for i in self.active(thresh):
            if i - last > quiet:
                out.append(i)
            last = i
        return out

    def freq(self, a, b, ch="L"):
        """Frequency in Hz from the rising zero crossings in [a, b)."""
        x = {"L": self.L, "R": self.R}[ch][int(a):int(b)]
        ups = [i for i in range(1, len(x)) if x[i - 1] < 0 <= x[i]]
        return (len(ups) - 1) * SR / (ups[-1] - ups[0]) if len(ups) > 1 else 0.0

    def active_frames(self, thresh=0.01):
        return len(self.active(thresh))


def write_wav(path, samples, rate=SR):
    """Mono 16-bit WAV from floats in -1..1."""
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b"".join(struct.pack("<h", int(round(max(-1, min(0.99997, s)) * 32768))) for s in samples))


# ---------------------------------------------------------------- the daemon

def short_tmp():
    d = tempfile.gettempdir()
    return d if len(d) < 50 else "/tmp"


def prime_plugins():
    """Compiles the plugins once (tbd does that at startup), so the per-test daemons only copy the result."""
    tmp = tempfile.mkdtemp(prefix="tb", dir=short_tmp())
    try:
        p = subprocess.Popen([os.path.join(ROOT, "build/tbd"), "--offline"], env=dict(os.environ, TB_SOCKET=tmp + "/s"),
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(3000):
            if os.path.exists(tmp + "/s") and p.poll() is None:
                time.sleep(0.05)
                break
            time.sleep(0.02)
        subprocess.run([os.path.join(ROOT, "build/tb"), "quit"], env=dict(os.environ, TB_SOCKET=tmp + "/s"), capture_output=True)
        p.wait(10)
    finally:
        shutil.rmtree(tmp, True)


prime_plugins()


class Tbd:
    """A tbd --offline in its own project root (own macros.tb and projects/, shared samples)."""

    def __init__(self, tmp):
        self.root = os.path.join(tmp, "root")
        self.work = os.path.join(tmp, "work")
        self.sock = os.path.join(tmp, "s")
        os.makedirs(os.path.join(self.root, "build"))
        os.makedirs(os.path.join(self.root, "projects"))
        os.makedirs(os.path.join(self.root, "plugins"))
        os.makedirs(self.work)
        shutil.copy2(os.path.join(ROOT, "build/tbd"), os.path.join(self.root, "build/tbd"))
        shutil.copy2(os.path.join(ROOT, "build/tb"), os.path.join(self.root, "build/tb"))
        shutil.copy2(os.path.join(ROOT, "macros.tb"), self.root)
        shutil.copytree(os.path.join(ROOT, "build/plugins"), os.path.join(self.root, "build/plugins"))  # compiled cache
        for name in os.listdir(os.path.join(ROOT, "plugins")):  # own folders (presets are written there), source symlinks keep the mtime, so the cache is hit
            os.makedirs(os.path.join(self.root, "plugins", name))
            os.symlink(os.path.join(ROOT, "plugins", name, name + ".cpp"), os.path.join(self.root, "plugins", name, name + ".cpp"))
        os.symlink(os.path.join(ROOT, "include"), os.path.join(self.root, "include"))
        os.symlink(os.path.join(ROOT, "samples"), os.path.join(self.root, "samples"))
        self.proc = None

    def start(self, *args):
        env = dict(os.environ, TB_SOCKET=self.sock)
        if self.proc:
            self.log.close()
        self.log = open(os.path.join(self.work, "..", "tbd.log"), "w")
        self.proc = subprocess.Popen([os.path.join(self.root, "build/tbd"), "--offline", *args], env=env, cwd=self.root,
                                     stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.time() + 30
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError("tbd exited: " + open(self.log.name).read())
            try:
                self.request("status")
                return
            except OSError:
                time.sleep(0.02)
        raise RuntimeError("tbd did not come up")

    def request(self, *args, cwd=None):
        """(ok, text) like tb: several words are several arguments, one string with spaces is a script."""
        msg = (cwd or self.work).encode() + b"\0" + b"".join(a.encode() + b"\0" for a in args)
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(60)
        try:
            s.connect(self.sock)
            s.sendall(msg)
            s.shutdown(socket.SHUT_WR)
            reply = b""
            while chunk := s.recv(65536):
                reply += chunk
        finally:
            s.close()
        text = reply.decode()
        return text[:1] == "0", text[1:]

    def stop(self):
        if self.proc and self.proc.poll() is None:
            try:
                self.request("quit")
                self.proc.wait(5)
            except Exception:
                self.proc.kill()
                self.proc.wait()
        if self.proc:
            self.log.close()


class TbTest(unittest.TestCase):
    """Fresh daemon per test; helpers for commands and rendering."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="tb", dir=short_tmp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.d = Tbd(self.tmp)
        self.addCleanup(self.d.stop)
        self.d.start()
        self.work = self.d.work
        self.root = self.d.root

    # ---- commands
    def run_cmd(self, cmd):
        return self.d.request(cmd)

    def ok(self, cmd):
        ok, text = self.run_cmd(cmd)
        self.assertTrue(ok, f"`{cmd}` failed: {text}")
        return text

    def err(self, cmd):
        ok, text = self.run_cmd(cmd)
        self.assertFalse(ok, f"`{cmd}` should fail but said: {text}")
        return text

    def status(self):
        return json.loads(self.ok("status json"))

    def track(self, name):
        for t in self.status()["tracks"]:
            if t["name"] == name:
                return t
        self.fail(f"no track {name}")

    def lfo(self, name):
        return next(l for l in self.status()["lfos"] if l["name"] == name)

    # ---- samples
    def click(self, name="click.wav", n=400, level=0.5):
        """A constant block of n frames: exact levels and onsets."""
        write_wav(os.path.join(self.work, name), [level] * n)
        return name

    def tone(self, name, hz, n=4000, level=0.5):
        write_wav(os.path.join(self.work, name), [level * math.sin(2 * math.pi * hz * i / SR) for i in range(n)])
        return name

    def project(self, name, text):
        """Writes projects/<name> in the daemon's root."""
        path = os.path.join(self.root, "projects", name)
        with open(path, "w") as f:
            f.write(text)
        return path

    # ---- rendering
    def render(self, bars=None, name="out.wav"):
        """Render the current project; returns (Wav, reply text)."""
        text = self.ok(f"render {name}" + (f" {bars}" if bars else ""))
        return Wav(os.path.join(self.work, name)), text

    def assertOnsets(self, wav, steps, tol=3, bpm=120, **kw):
        """Sound starts exactly at these (0-based, possibly fractional) steps."""
        got = wav.onsets(**kw)
        want = [round(s * step_frames(bpm)) for s in steps]
        self.assertEqual(len(got), len(want), f"onsets at steps {[round(g / step_frames(bpm), 3) for g in got]}, wanted {steps}")
        for g, w in zip(got, want):
            self.assertAlmostEqual(g, w, delta=tol, msg=f"onset at step {g / step_frames(bpm):.3f}, wanted {w / step_frames(bpm):.3f}")

#!/usr/bin/env python3
"""
yt_transcript.py – lädt das Transkript eines YouTube-Videos herunter.

Nutzt yt-dlp (Arch: `sudo pacman -S yt-dlp`) als Subprozess –
keine zusätzlichen pip-Pakete nötig, nur stdlib.

Verwendung:
    python3 yt_transcript.py <YouTube-URL-oder-Video-ID>

Verhalten:
    - Erfolg: NUR der Transkript-Text auf stdout, exit code 0.
    - Fehler: NUR die Fehlermeldung von yt-dlp (bzw. dieses Scripts)
      auf stderr, exit code 1.

Sprachlogik:
    YouTube blockt aktuell (2026) Anfragen nach automatisch
    ÜBERSETZTEN Auto-Captions mit HTTP 429, wenn mehrere Sprachen auf
    einmal angefragt werden. Deshalb:
    1. Video-Originalsprache per `--dump-json` ermitteln.
    2. Untertitel-Kandidaten NACHEINANDER (nie kombiniert) probieren,
       priorisiert: manuell erstellte in der Originalsprache, manuell
       de/en, automatisch generierte in der Originalsprache,
       automatisch generierte de/en.
    3. Bei HTTP 429 bei Auto-Captions einmalig mit Wartezeit erneut
       versuchen (das behebt das Problem laut yt-dlp-Issue-Tracker
       zuverlässig).
"""

import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Optional


def get_video_language(url: str) -> Optional[str]:
    """Ermittelt die von YouTube erkannte Originalsprache des Videos."""
    result = subprocess.run(
        ["yt-dlp", "--skip-download", "--dump-json", url],
        capture_output=True, text=True,
    )
    if result.returncode != 0:
        return None
    try:
        info = json.loads(result.stdout)
    except json.JSONDecodeError:
        return None
    return info.get("language")


def try_download_subs(url: str, tmpdir: str, lang: str, auto: bool, sleep_subtitles: int = 0) -> str:
    """Gibt bei Erfolg den Pfad der .vtt-Datei zurück, sonst eine leere Zeichenkette.
    Das stderr von yt-dlp wird über die Rückgabe des CompletedProcess mitgeteilt."""
    cmd = [
        "yt-dlp",
        "--skip-download",
        "--write-auto-subs" if auto else "--write-subs",
        "--extractor-args", "youtube:skip=translated_subs",
        "--sub-langs", lang,
        "--sub-format", "vtt",
        "--output", os.path.join(tmpdir, "%(id)s"),
    ]
    if sleep_subtitles:
        cmd += ["--sleep-subtitles", str(sleep_subtitles)]
    cmd.append(url)

    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode == 0:
        files = glob.glob(os.path.join(tmpdir, f"*.{lang}*.vtt"))
        if files:
            return files[0]
    return ""


def vtt_to_text(path: str) -> str:
    with open(path, encoding="utf-8") as fh:
        raw_lines = fh.read().splitlines()

    text_lines = []
    for line in raw_lines:
        line = line.strip()
        if not line:
            continue
        if line.startswith(("WEBVTT", "NOTE", "Kind:", "Language:", "STYLE")):
            continue
        if "-->" in line:
            continue
        if re.fullmatch(r"\d+", line):
            continue
        clean = re.sub(r"<[^>]+>", "", line).strip()
        if clean:
            text_lines.append(clean)

    # Auto-generierte Untertitel wiederholen wegen "rolling captions"
    # oft dieselbe Zeile mehrfach hintereinander -> deduplizieren.
    deduped = []
    for l in text_lines:
        if not deduped or deduped[-1] != l:
            deduped.append(l)
    return "\n".join(deduped)


def main() -> int:
    if len(sys.argv) != 2:
        print("Verwendung: yt_transcript.py <YouTube-URL-oder-Video-ID>", file=sys.stderr)
        return 1

    if shutil.which("yt-dlp") is None:
        print("yt-dlp ist nicht installiert. Installiere es mit: sudo pacman -S yt-dlp", file=sys.stderr)
        return 1

    url = sys.argv[1]
    video_lang = get_video_language(url)

    # Kandidaten in Prioritätsreihenfolge: (Sprache, ist_auto)
    langs_ordered = []
    for l in (video_lang, "de", "en"):
        if l and l not in langs_ordered:
            langs_ordered.append(l)

    candidates = [(l, False) for l in langs_ordered] + [(l, True) for l in langs_ordered]

    last_error = f"Für dieses Video sind keine Untertitel ({'/'.join(langs_ordered) or 'de/en'}) verfügbar."

    with tempfile.TemporaryDirectory() as tmpdir:
        for lang, auto in candidates:
            cmd = [
                "yt-dlp", "--skip-download",
                "--write-auto-subs" if auto else "--write-subs",
                "--extractor-args", "youtube:skip=translated_subs",
                "--sub-langs", lang,
                "--sub-format", "vtt",
                "--output", os.path.join(tmpdir, "%(id)s"),
                url,
            ]
            result = subprocess.run(cmd, capture_output=True, text=True)

            if result.returncode != 0:
                last_error = result.stderr.strip() or result.stdout.strip()
                # Bekanntes 429-Problem bei Auto-Captions: einmal mit Wartezeit erneut versuchen
                if auto and "429" in last_error:
                    cmd_retry = cmd[:-1] + ["--sleep-subtitles", "65", url]
                    result = subprocess.run(cmd_retry, capture_output=True, text=True)
                    if result.returncode != 0:
                        last_error = result.stderr.strip() or result.stdout.strip()
                        continue
                else:
                    continue

            files = glob.glob(os.path.join(tmpdir, "*.vtt"))
            if files:
                print(vtt_to_text(files[0]))
                return 0

        print(last_error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

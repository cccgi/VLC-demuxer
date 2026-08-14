#!/usr/bin/env python3
"""
upload_to_youtube.py -- bulk upload reconstructed .mkv/.mp4 karaoke files
to a specific YouTube playlist (private or unlisted), for private
on-the-go phone access.

Since YouTube only keeps ONE audio track per video (it will silently
discard any additional tracks on ingest), this script makes a TEMPORARY
reordered copy with the KARAOKE track first before uploading -- so the
uploaded video preserves the karaoke version, while your local files
(with whatever track order you've set up for VLC/Photos/SKPlayer) stay
untouched. The temp copy is deleted after a successful upload.

===========================================================================
IMPORTANT -- ONE-TIME SETUP REQUIRED (cannot be skipped, this is how
Google's API security works -- there's no way to just reuse a browser
session for API calls):

1. Go to https://console.cloud.google.com/ and create a new project
   (or use an existing one).
2. Enable the "YouTube Data API v3" for that project (APIs & Services
   > Library > search for it > Enable).
3. Configure the OAuth consent screen (APIs & Services > OAuth consent
   screen). Choose "External", fill in the required fields, and add
   your own Google account under "Test users" (this lets you use the
   app without needing Google's full verification review, since it's
   just for your own personal use).
4. Create credentials: APIs & Services > Credentials > Create
   Credentials > OAuth client ID > Application type: "Desktop app".
   Download the resulting JSON file and save it as:
       client_secrets.json
   in this same folder.
5. pip install google-api-python-client google-auth-httplib2 google-auth-oauthlib

The FIRST time you run this script, it will open a browser window asking
you to log in and approve access -- just use whichever Google account is
already signed in. After that, a token.json file is saved here and you
won't be asked again (until the token expires or is revoked).

===========================================================================
IMPORTANT -- QUOTA LIMITS: YouTube Data API's default daily quota is
10,000 units. Each video upload costs ~1,600 units, plus ~50 units to add
it to a playlist -- so by default you get roughly 6 uploads per day, NOT
true bulk processing. This script is built to handle that gracefully:
it stops cleanly when quota runs out and picks up exactly where it left
off the next time you run it (already-uploaded files are tracked and
skipped). You can request a quota increase from Google Cloud Console
(APIs & Services > YouTube Data API v3 > Quotas) if you need more.
===========================================================================

Usage:
    # First, find your playlist's ID:
    python3 upload_to_youtube.py --list-playlists

    # Then upload a folder (recursive) to that playlist:
    python3 upload_to_youtube.py /path/to/mkv_folder --playlist-id PLxxxxxxxxxxxx

    # Single file:
    python3 upload_to_youtube.py "/path/to/song.mkv" --playlist-id PLxxxxxxxxxxxx

Options:
    --playlist-id ID      Target playlist ID (required unless --list-playlists)
    --list-playlists       List your playlists with their IDs, then exit
    --privacy {private,unlisted}   Video privacy status (default: private)
    --limit N               Only process first N files (for testing)
    --on-low-space {exit,pause}    Behavior when temp-file drive runs low
                                    on space (default: exit)
"""

import sys
import os
import subprocess
import shutil
import argparse
import csv
import time
import tempfile

try:
    from google.oauth2.credentials import Credentials
    from google_auth_oauthlib.flow import InstalledAppFlow
    from google.auth.transport.requests import Request
    from googleapiclient.discovery import build
    from googleapiclient.http import MediaFileUpload
    from googleapiclient.errors import HttpError
except ImportError:
    print("ERROR: missing required packages. Install with:")
    print("  pip install google-api-python-client google-auth-httplib2 google-auth-oauthlib")
    sys.exit(1)

SCOPES = ["https://www.googleapis.com/auth/youtube.upload",
          "https://www.googleapis.com/auth/youtube"]
CLIENT_SECRETS_FILE = "client_secrets.json"
TOKEN_FILE = "token.json"


def get_authenticated_service():
    creds = None
    if os.path.exists(TOKEN_FILE):
        creds = Credentials.from_authorized_user_file(TOKEN_FILE, SCOPES)
    if not creds or not creds.valid:
        if creds and creds.expired and creds.refresh_token:
            creds.refresh(Request())
        else:
            if not os.path.exists(CLIENT_SECRETS_FILE):
                print(f"ERROR: {CLIENT_SECRETS_FILE} not found. See the setup "
                      f"instructions at the top of this script.")
                sys.exit(1)
            flow = InstalledAppFlow.from_client_secrets_file(CLIENT_SECRETS_FILE, SCOPES)
            print("Opening browser for one-time Google authorization...")
            creds = flow.run_local_server(port=0)
        with open(TOKEN_FILE, "w") as f:
            f.write(creds.to_json())
    return build("youtube", "v3", credentials=creds)


def list_playlists(youtube):
    print("Your playlists:\n")
    request = youtube.playlists().list(part="snippet,status", mine=True, maxResults=50)
    while request:
        response = request.execute()
        for item in response.get("items", []):
            print(f"  {item['id']}  |  {item['status']['privacyStatus']:10s}  |  {item['snippet']['title']}")
        request = youtube.playlists().list_next(request, response)


def check_disk_space(folder, needed_bytes, on_low_space, poll_interval=30, safety_factor=1.15):
    required = int(needed_bytes * safety_factor)
    while True:
        free = shutil.disk_usage(folder).free
        if free >= required:
            return True
        msg = (f"\n  LOW DISK SPACE for temp files: {free/1e9:.2f} GB free, "
               f"need ~{required/1e9:.2f} GB.")
        if on_low_space == "exit":
            print(msg)
            print("  Stopping here. Free up space and re-run the same command --")
            print("  already-uploaded files are tracked and skipped automatically.")
            return False
        else:
            print(msg)
            print(f"  Waiting ({poll_interval}s poll)...")
            time.sleep(poll_interval)


def get_audio_tracks(path):
    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "a",
         "-show_entries", "stream=index:stream_tags=title",
         "-of", "csv=p=0", path],
        capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if probe.returncode != 0:
        raise RuntimeError(f"ffprobe failed: {probe.stderr[-500:]}")
    tracks = []
    for line in probe.stdout.strip().splitlines():
        parts = line.split(",", 1)
        idx = parts[0]
        title = parts[1] if len(parts) > 1 else ""
        tracks.append((idx, title))
    return tracks


def make_karaoke_first_copy(src_path, tmpdir):
    """Build a temp copy with the karaoke track as audio stream 0,
    regardless of the source file's current order -- detected by title
    text, not by assuming a fixed position."""
    tracks = get_audio_tracks(src_path)
    if not tracks:
        raise RuntimeError("No audio tracks found")

    karaoke = [t for t in tracks if "karaoke" in t[1].lower()]
    others = [t for t in tracks if "karaoke" not in t[1].lower()]

    if not karaoke:
        print("    (no track titled 'karaoke' found -- uploading with existing "
              "track order unchanged)")
        ordered = tracks
    else:
        ordered = karaoke + others  # karaoke track(s) first, then the rest

    ext = os.path.splitext(src_path)[1]
    temp_path = os.path.join(tmpdir, "upload_temp" + ext)

    cmd = ["ffmpeg", "-y", "-i", src_path, "-map", "0:v"]
    for idx, _ in ordered:
        cmd += ["-map", f"0:{idx}"]
    cmd += ["-c", "copy"]
    for i, (_, title) in enumerate(ordered):
        if title:
            cmd += [f"-metadata:s:a:{i}", f"title={title}"]
    cmd += [temp_path]

    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(temp_path):
        raise RuntimeError(f"ffmpeg reorder failed: {proc.stderr[-800:]}")
    return temp_path


def upload_video(youtube, file_path, title, privacy_status):
    body = {
        "snippet": {"title": title[:100], "description": "Karaoke video (private upload)"},
        "status": {"privacyStatus": privacy_status},
    }
    media = MediaFileUpload(file_path, chunksize=-1, resumable=True)
    request = youtube.videos().insert(part="snippet,status", body=body, media_body=media)

    response = None
    while response is None:
        status, response = request.next_chunk()
        if status:
            print(f"    upload progress: {int(status.progress() * 100)}%")
    return response["id"]


def add_to_playlist(youtube, playlist_id, video_id):
    youtube.playlistItems().insert(
        part="snippet",
        body={"snippet": {"playlistId": playlist_id,
                           "resourceId": {"kind": "youtube#video", "videoId": video_id}}}
    ).execute()


def gather_files(input_path, limit):
    if os.path.isfile(input_path):
        files = [input_path]
    else:
        files = []
        for root, _, fns in os.walk(input_path):
            for fn in fns:
                if fn.lower().endswith((".mkv", ".mp4")):
                    files.append(os.path.join(root, fn))
        files.sort()
    if limit:
        files = files[:limit]
    return files


def main():
    ap = argparse.ArgumentParser(description="Bulk-upload karaoke videos to a private/unlisted YouTube playlist")
    ap.add_argument("input_path", nargs="?", default=None)
    ap.add_argument("--playlist-id", default=None)
    ap.add_argument("--list-playlists", action="store_true")
    ap.add_argument("--privacy", choices=["private", "unlisted"], default="private")
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--on-low-space", choices=["exit", "pause"], default="exit")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        print("ERROR: ffmpeg not found on PATH.")
        sys.exit(1)

    youtube = get_authenticated_service()

    if args.list_playlists:
        list_playlists(youtube)
        return

    if not args.input_path or not args.playlist_id:
        print("ERROR: input_path and --playlist-id are required (unless using --list-playlists).")
        sys.exit(1)

    files = gather_files(args.input_path, args.limit)
    base_dir = args.input_path if os.path.isdir(args.input_path) else os.path.dirname(args.input_path)
    print(f"Found {len(files)} file(s) to consider.\n")

    report_path = os.path.join(base_dir, "_youtube_upload_report.csv")
    already_done = set()
    if os.path.exists(report_path):
        with open(report_path, newline="", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if row.get("status") == "OK":
                    already_done.add(row["file"])

    results = []
    quota_hit = False
    for i, path in enumerate(files, 1):
        rel = os.path.relpath(path, base_dir)
        if rel in already_done:
            print(f"[{i}/{len(files)}] {rel} -> already uploaded, skipping")
            continue

        print(f"[{i}/{len(files)}] {rel}")
        title = os.path.splitext(os.path.basename(path))[0]

        with tempfile.TemporaryDirectory() as tmpdir:
            if not check_disk_space(tmpdir, os.path.getsize(path), args.on_low_space):
                break

            row = {"file": rel}
            try:
                temp_upload_path = make_karaoke_first_copy(path, tmpdir)
                video_id = upload_video(youtube, temp_upload_path, title, args.privacy)
                add_to_playlist(youtube, args.playlist_id, video_id)
                row["status"] = "OK"
                row["video_id"] = video_id
                print(f"    -> OK (https://youtu.be/{video_id})")
            except HttpError as e:
                reason = str(e)
                if "quotaExceeded" in reason or "dailyLimitExceeded" in reason:
                    print("    -> STOPPED: YouTube API daily quota exceeded.")
                    print("       Re-run this same command tomorrow -- already-uploaded")
                    print("       files are tracked and will be skipped automatically.")
                    quota_hit = True
                elif "uploadLimitExceeded" in reason:
                    print("    -> STOPPED: YouTube channel upload limit reached.")
                    print("       This is a separate, per-channel restriction (common for")
                    print("       new/unverified channels) -- not the same as API quota.")
                    print("       Verifying your channel (YouTube Studio > Settings > Channel")
                    print("       > Feature eligibility, verify via phone number) typically")
                    print("       lifts this. Otherwise it resets on a rolling ~24h window --")
                    print("       re-run this same command later and already-uploaded files")
                    print("       will be skipped automatically.")
                    quota_hit = True
                else:
                    row["status"] = f"FAILED: {e}"
                    print(f"    -> FAILED: {e}")
            except Exception as e:
                row["status"] = f"FAILED: {e}"
                print(f"    -> FAILED: {e}")

        if quota_hit:
            break

        results.append(row)
        fieldnames = sorted({k for r in results for k in r.keys()} | {"file", "status"})
        write_header = not os.path.exists(report_path)
        mode = "a" if os.path.exists(report_path) else "w"
        with open(report_path, mode, newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            if write_header:
                writer.writeheader()
            writer.writerow(row)

    ok = sum(1 for r in results if r.get("status") == "OK")
    failed = sum(1 for r in results if str(r.get("status", "")).startswith("FAILED"))
    print(f"\nDone this run. {ok} uploaded, {failed} failed. Report: {report_path}")


if __name__ == "__main__":
    main()

import concurrent.futures
import os
import re
import threading
import requests

API_SHOW_URL = "https://everyfra.me/api/shows/spongebob/media"
OUTPUT_DIR = os.path.dirname(os.path.abspath(__file__))
FRAMES_DIR = os.path.join(OUTPUT_DIR, "spongebob_frames")
TARGET_NEW_FRAMES = 600
FRAME_STEP = 20
MAX_WORKERS = 8
S01E01_ID = "5d194551-fdc1-4f6b-ae68-c276a181c321"

HEADERS = {
    "User-Agent": (
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
        "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"
    )
}

def is_valid_image(data: bytes) -> bool:
    if len(data) < 5000:
        return False
    return data.startswith(b"\xff\xd8") or data.startswith(b"\x89PNG")

def get_existing_s01e01_indices(frames_dir: str) -> set[int]:
    indices = set()
    if not os.path.isdir(frames_dir):
        return indices
    for name in os.listdir(frames_dir):
        m = re.match(r"^frame_(\d+)\.jpg$", name, re.IGNORECASE)
        if m:
            indices.add(int(m.group(1)))
    return indices

def download_one(session: requests.Session, ep_id: str, season: int, episode: int, frame_idx: int):
    url = f"https://everyfra.me/api/media/{ep_id}/frames/{frame_idx}/image"
    try:
        resp = session.get(url, headers=HEADERS, timeout=15)
    except Exception:
        return (frame_idx, "error", None)
    if resp.status_code == 404:
        return (frame_idx, "404", None)
    if resp.status_code != 200:
        return (frame_idx, f"status_{resp.status_code}", None)
    if not is_valid_image(resp.content):
        return (frame_idx, "invalid", None)
    fname = f"s{season:02d}e{episode:02d}_f{frame_idx:04d}.jpg"
    return (frame_idx, "ok", (fname, resp.content))

def main():
    os.makedirs(FRAMES_DIR, exist_ok=True)
    existing_s01e01 = get_existing_s01e01_indices(FRAMES_DIR)
    already_prefixed = {
        name for name in os.listdir(FRAMES_DIR)
        if re.match(r"^s\d+e\d+_f\d+\.jpg$", name, re.IGNORECASE)
    }

    print(f"Fetching SpongeBob episodes from {API_SHOW_URL} ...")
    resp = requests.get(API_SHOW_URL, headers=HEADERS, timeout=20)
    resp.raise_for_status()
    items = resp.json().get("results", [])
    episodes = [it for it in items if it.get("type") == "episode"]
    episodes.sort(key=lambda e: (int(e.get("season", 0)), int(e.get("episode", 0))))
    print(f"Found {len(episodes)} episodes.")

    downloaded_new = 0
    lock = threading.Lock()
    session = requests.Session()

    for ep in episodes:
        if downloaded_new >= TARGET_NEW_FRAMES:
            break
        ep_id = ep["id"]
        season = int(ep.get("season", 0))
        episode = int(ep.get("episode", 0))
        title = ep.get("title", "")

        # Estimate upper bound of frames if timestamps & frameRate exist
        timestamps = ep.get("timestamps")
        frame_rate = ep.get("frameRate") or 4
        if isinstance(timestamps, list) and len(timestamps) >= 2:
            dur = max(1, int(timestamps[1]) - int(timestamps[0]))
            max_est = max(200, dur * int(frame_rate) + 200)
        else:
            max_est = 4000

        candidate_indices = []
        for idx in range(21, max_est, FRAME_STEP):
            if ep_id == S01E01_ID and idx in existing_s01e01:
                continue
            fname = f"s{season:02d}e{episode:02d}_f{idx:04d}.jpg"
            if fname in already_prefixed:
                continue
            candidate_indices.append(idx)

        if not candidate_indices:
            continue

        # Process in batches so we stop promptly at 404 or TARGET_NEW_FRAMES
        batch_size = MAX_WORKERS * 2
        hit_404 = False
        for start in range(0, len(candidate_indices), batch_size):
            if downloaded_new >= TARGET_NEW_FRAMES or hit_404:
                break
            batch = candidate_indices[start:start + batch_size]
            with concurrent.futures.ThreadPoolExecutor(max_workers=MAX_WORKERS) as ex:
                futures = [
                    ex.submit(download_one, session, ep_id, season, episode, idx)
                    for idx in batch
                ]
                results = [f.result() for f in futures]
            results.sort(key=lambda x: x[0])

            for f_idx, status, payload in results:
                if status == "404":
                    hit_404 = True
                    break
                if status == "ok" and payload is not None:
                    fname, content = payload
                    with lock:
                        if downloaded_new >= TARGET_NEW_FRAMES:
                            break
                        out_path = os.path.join(FRAMES_DIR, fname)
                        with open(out_path, "wb") as f:
                            f.write(content)
                        already_prefixed.add(fname)
                        downloaded_new += 1
                        if downloaded_new % 50 == 0 or downloaded_new == TARGET_NEW_FRAMES:
                            print(f"[{downloaded_new}/{TARGET_NEW_FRAMES}] Saved {fname} (S{season:02d}E{episode:02d} {title})")

    total_jpgs = sum(
        1 for n in os.listdir(FRAMES_DIR)
        if n.lower().endswith((".jpg", ".jpeg", ".png")) and ":" not in n
    )
    print(f"Done! Newly downloaded: {downloaded_new}, Total valid images in {FRAMES_DIR}: {total_jpgs}")

if __name__ == "__main__":
    main()

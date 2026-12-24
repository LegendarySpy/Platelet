"""Makes a made-up home folder to try Platelet on: tools/demo.py FOLDER

Every big file is an APFS clone of one block of random bytes, so gigabytes of demo take
almost no space."""
import os, random, subprocess, sys

root = sys.argv[1]
if os.path.exists(root):
    sys.exit(f"{root} already exists")
rng = random.Random(7)
os.makedirs(root)
seed = os.path.join(root, ".seed")
SIZES = [512, 256, 128, 64, 32, 16, 8, 4, 2, 1]  # MB


def seed_file(mb):
    path = f"{seed}-{mb}"
    if not os.path.exists(path):
        with open(path, "wb") as f:
            for _ in range(mb):
                f.write(os.urandom(1 << 20))
    return path


def put(path, mb):
    """A file of about `mb` megabytes."""
    path = os.path.join(root, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if mb < 1:
        with open(path, "wb") as f:
            f.write(os.urandom(int(mb * (1 << 20)) + 1))
        return
    size = next(s for s in SIZES if s <= mb)
    subprocess.run(["cp", "-c", seed_file(size), path], check=True)


def many(folder, names, ext, count, low, high):
    for i in range(count):
        put(f"{folder}/{rng.choice(names)} {i + 1}.{ext}", rng.uniform(low, high))


put("Movies/Summer in Lisbon.mov", 512)
put("Movies/Birthday.mp4", 256)
put("Movies/Drone Footage/Coast.mov", 512)
put("Movies/Drone Footage/Forest.mov", 256)
put("Movies/Drone Footage/Harbor.mov", 128)
many("Movies/Clips", ["Clip", "Take", "Shot"], "mov", 14, 8, 70)
many("Pictures/Photos 2025", ["IMG", "DSC"], "heic", 160, 1, 9)
many("Pictures/Photos 2026", ["IMG", "DSC"], "heic", 220, 1, 9)
many("Pictures/Raw", ["DSC"], "dng", 40, 16, 40)
many("Music/Library", ["Track", "Song"], "m4a", 90, 4, 12)
many("Music/Recordings", ["Demo", "Session"], "wav", 12, 32, 70)
many("Documents/Reports", ["Report", "Summary"], "pdf", 40, 0.3, 9)
many("Documents/Slides", ["Deck", "Review"], "key", 12, 8, 40)
put("Documents/Thesis.pdf", 16)
put("Documents/Budget.xlsx", 1)
put("Documents/House Plans.dwg", 64)
put("Downloads/Installer.dmg", 256)
put("Downloads/Fonts.zip", 64)
put("Downloads/Archive 2024.zip", 128)
many("Downloads", ["Scan", "Invoice", "Receipt"], "pdf", 20, 0.2, 3)
put("Models/llama-8b-q4.gguf", 512)
put("Models/whisper-large.safetensors", 256)
many("Code/weather/node_modules/pkg", ["index", "lib", "util"], "js", 500, 0.02, 0.6)
many("Code/weather/src", ["view", "model"], "ts", 40, 0.01, 0.1)
many("Code/engine/target/debug/deps", ["core", "render"], "rlib", 60, 1, 17)
many("Code/engine/src", ["mod", "scene"], "rs", 60, 0.01, 0.1)
many("Library/Caches/Browser", ["blob"], "cache", 260, 0.1, 3)
many("Library/Caches/Player", ["segment"], "bin", 60, 1, 5)
many("Library/Application Support/Mail Archive", ["Box"], "db", 6, 16, 65)
put("Library/Developer/Xcode/DerivedData/App/Build.noindex/Products.bin", 128)
for mb in SIZES:
    if os.path.exists(f"{seed}-{mb}"):
        os.remove(f"{seed}-{mb}")

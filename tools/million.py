"""Makes a folder of a million entries to measure with: tools/million.py FOLDER"""
import multiprocessing, os, sys

root = sys.argv[1]
if os.path.exists(root):
    sys.exit(f"{root} already exists")
EXTS = ["txt", "jpg", "mov", "js", "zip", "db", "mp3", "bin", "rs", "pdf"]
TOPS, SUBS, FILES = 100, 100, 99  # 100 + 100*100 folders, 990,000 files: 1,000,100 entries


def one(top):
    for sub in range(SUBS):
        d = f"{root}/group {top:03}/folder {sub:03}"
        os.makedirs(d)
        for i in range(FILES):
            fd = os.open(f"{d}/file {i:04}.{EXTS[(top + i) % 10]}", os.O_CREAT | os.O_WRONLY, 0o644)
            if i % 10 == 0:
                os.write(fd, b"x" * (1 + (top * 131 + sub * 17 + i * 977) % 60000))
            os.close(fd)


if __name__ == "__main__":
    with multiprocessing.Pool(8) as p:
        p.map(one, range(TOPS))

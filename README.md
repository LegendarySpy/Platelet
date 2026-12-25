# Platelet

A map of what is taking up space on your Mac. Every file is a rectangle as large as the space it uses, so the big ones are easy to find. It is a native app written in [Blood](https://github.com/anomalyco/blood).

![The map of a folder, with one video selected](docs/map.png)

- Click to select, double-click a folder to go in.
- Pinch to zoom in around the pointer and read more names, and scroll with two fingers to move around. Escape shows the whole map again.
- Drag a rectangle to the Trash in the window or in the Dock, or press Command-Delete. Put Back undoes it.
- Color by file type, folder, age, or what macOS protects.
- Search by name, kind, size, or date. Command-Shift-F shows only the matches.
- Storage and Snapshots shows where a disk's space is, including the parts that are not files.

Platelet uses no network and collects nothing. It keeps the names, sizes, and dates it found in `~/Library/Application Support/Platelet`, so a folder opens at once next time. File > Forget Saved Scans deletes them, and File > Remember Scans turns this off.

| | |
|---|---|
| ![Dark mode](docs/dark.png) | ![Searching](docs/search.png) |

## Build

You need an Apple Silicon Mac with macOS 15 or later, the Xcode command line tools, and Blood 0.0.22 (commit `0d07ddcf89721ce27cff19f8a346029fc0f28937`) on your `PATH`. `workspace.blood` and `package.lock` pin both.

```sh
tools/build.sh               # makes build/Platelet.app
blood test core              # 26 tests
blood test mac               # 6 tests
blood test app               # 9 tests
```

The app is signed for your own Mac only. To give it to others, sign it with a Developer ID and have Apple notarize it.

To see every folder, add Platelet under System Settings > Privacy & Security > Full Disk Access. Without it Platelet still works, and says how many folders it could not read.

## How it is put together

| Folder | What is in it |
|---|---|
| `core` | Scanning, the tree, layout, search, protection rules, and the saved index. No window, no macOS calls of its own. |
| `mac` | Everything asked of macOS, in one Objective-C file and its Blood declarations: menus, Trash, Quick Look, file events, volumes, snapshots. |
| `app` | The window. State goes in, a picture comes out; `update.blood` is the only way state changes. |
| `bench` | Timings without a window. |
| `tools` | The bundle, the icon, and the folders used for testing. |

The scanner is the one from Blood's own `bdu`, run in steps of a tenth of a second so the map fills in while it works. Two scanners run beside the window: one for the first scan and one that reads changed folders again. After a scan Platelet follows the file system's change events, and when a folder is reopened it asks for the events it missed and reads only those folders.

Another platform would need its own `mac`.

### Moving to the Trash

Platelet only ever moves things to the Trash, through macOS. It never deletes, empties the Trash, or asks for a password. Right before a move it checks that the same file is still there (volume, inode, kind, size, and dates), that no folder on the way is now a link, and that nothing protected is inside. If any of that fails it does nothing and says why. Large items, and ones an app manages, ask first.

## Speed

Compared with Disk Inventory X 1.3 on the same Apple Silicon Mac (macOS 27.3), taking turns, after both had read the folder before. Disk Inventory X times are its own log's "loading time"; it is an Intel app, so it runs through Rosetta.

| | Platelet | Disk Inventory X |
|---|---|---|
| Scan about 385,000 items (35 GB) | 0.7 to 1.4 s | 13.1 to 15.5 s |
| Scan 1,000,101 items | 1.3 to 2.3 s | 48.5 to 49.3 s |
| Memory with 1,000,101 items, after a scan | 187 to 202 MB | 1,602 MB |
| Scan again, few changes | under 0.25 s | reads everything |
| Reopen 1,000,101 items | 0.3 s | scans again |
| App size | 2.6 MB | 14 MB |

A hard link is counted once, as `du` does. Disk Inventory X counts each name, so its totals can be higher.

Against the goals set for the first version:

| | Goal | Measured |
|---|---|---|
| App size | under 10 MB | 2.6 MB |
| Scan a million items, warm | under 5 s | 1.3 to 2.3 s |
| Reopen a million items | under 0.5 s | 0.28 to 0.32 s |
| Animation | up to 120 fps | 8.3 ms a frame at the median, 107 fps on average |
| Processor use when idle | near zero | none measurable in 15 s |
| Memory with a million items | under 150 MB | 139 to 163 MB reopened, **187 to 202 MB** after a scan |
| Memory before a scan | under 30 MB | **about 75 MB** |

The memory goals are missed. Blood's smallest example window takes 32 MB by itself, and the buffers of a Retina window this size take 28 MB or more on top, growing with the window. After a scan, the rest is buffers the scanner's threads keep.

Nearly all of a scan is macOS reading folders, so what counts is keeping it busy. The threads never stop for each other or for the window: each hands over what it has found every tenth of a second and goes on. Four threads are fastest when the folders are in memory, and eight when they have to come from the disk, so Platelet watches how busy its threads are and picks one or the other.

| | Platelet | A bare C program that only lists |
|---|---|---|
| Home folder, 4,056,000 items | 13.9 to 14.4 s | 15.5 to 18.8 s |
| Startup disk, 6,682,000 items | 22.8 to 22.9 s | |

Scan Again reads only the folders macOS says have changed. In that home folder it took 0.01 to 0.1 s with next to nothing changed. When macOS cannot say, or more than 20,000 folders changed, everything is read. Scan Everything Again always does that.

To measure again: `tools/million.py FOLDER`, `blood build plat.bench.main -o build/bench`, `build/bench FOLDER`.

## Not there yet

- One item can be selected at a time.
- Copies made on the same APFS disk share their space, and macOS does not say how much. Each is counted in full, so files can add up to more than the disk holds.
- macOS does not give the size of a snapshot without an administrator, so Platelet lists snapshots without sizes. It cannot delete them.
- Files that are only in the cloud are marked by the flag macOS sets. This is untested with a real cloud folder.
- Scans are not compared over time.
- A screen reader hears the selected item, the sidebar, and every button, but not each rectangle on the map. The arrow keys move the selection.

## License

MIT. Blood and its `bdu`, `walk`, and `ui` packages are MIT too; see `NOTICE`.

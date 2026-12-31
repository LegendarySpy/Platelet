<h1 align="center">Platelet</h1>
<p align="center"><img src="docs/icon.png" width="128" alt=""></p>
<p align="center">A super fast map of what's taking up space on your Mac or PC, written in <a href="https://github.com/anomalyco/blood">Blood</a>.</p>
<p align="center"><b><a href="https://github.com/LegendarySpy/Platelet/releases/latest">Download Platelet</a></b><br>Apple Silicon with macOS 15 or later, or 64-bit Windows 10 or 11</p>

![Platelet](docs/map.png)

Boxes scale with file size. Find something you don't need and drag it to the Trash or Recycle Bin.

If you want it to see everything, give it Full Disk Access in System Settings on a Mac, or run it as administrator on Windows.

Platelet updates itself. When it opens, and once a day after that, it asks GitHub for the latest version. That is all it goes online for, and nothing about you or your files is sent.

## Speed

| | Platelet | Disk Inventory X |
|---|---|---|
| 1 million files | about 2 s | 49 s |
| Memory | about 200 MB | 1.6 GB |
| App size | 2.7 MB | 14 MB |

A startup disk with 6.7 million files takes about 23 seconds. After that it only reads what changed, so scanning again is close to instant.

## Build

You need Blood 0.0.28.

On an Apple Silicon Mac with macOS 15 or later and the Xcode command line tools, this makes `build/Platelet.app`:

```sh
tools/build.sh
```

On Windows, with Visual Studio's C++ tools and LLVM, this makes `build\Platelet.exe`. Run it from the x64 Native Tools prompt:

```bat
blood build plat.app.main -o build\Platelet.exe
```

A Mac can build that one too, with `tools/build-windows.sh`.

## License

MIT

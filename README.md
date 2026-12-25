<h1 align="center">Platelet</h1>
<p align="center"><img src="docs/icon.png" width="128" alt=""></p>
<p align="center">A super fast map of what's taking up space on your Mac, written in <a href="https://github.com/anomalyco/blood">Blood</a>.</p>
<p align="center"><b><a href="https://github.com/LegendarySpy/Platelet/releases/latest">Download Platelet</a></b><br>Apple Silicon, macOS 15 or later</p>

![Platelet](docs/map.png)

Boxes scale with file size. Find something you don't need and drag it to the Trash.

Give it Full Disk Access in System Settings if you want it to see everything.

## Speed

| | Platelet | Disk Inventory X |
|---|---|---|
| 1 million files | about 2 s | 49 s |
| Memory | about 200 MB | 1.6 GB |
| App size | 2.7 MB | 14 MB |

A startup disk with 6.7 million files takes about 23 seconds. After that it only reads what changed, so scanning again is close to instant.

## Build

You need an Apple Silicon Mac on macOS 15 or later, the Xcode command line tools, and Blood 0.0.22.

```sh
tools/build.sh
```

The app ends up in `build/Platelet.app`.

## License

MIT

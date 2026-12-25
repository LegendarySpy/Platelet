"""The disk image's window, for dmgbuild."""
files = ["build/Platelet.app"]
symlinks = {"Applications": "/Applications"}
icon = "app/icon/Platelet.icns"
format = "ULFO"
window_rect = ((200, 200), (540, 360))
icon_size = 128
icon_locations = {"Platelet.app": (140, 160), "Applications": (400, 160)}

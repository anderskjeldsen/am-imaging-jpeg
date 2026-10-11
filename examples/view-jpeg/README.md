# view-jpeg

Loads a JPEG with `Am.Imaging.Jpeg.JpegLoader` and shows it in an
am-uix window, scaled to fit while keeping its aspect ratio.

```
make build            # m68k, via the amiga-gcc docker image
make build-morphos    # MorphOS PPC
make run-macos-arm    # dev host, am-uix's SDL2 backend
```

Every target passes `-lpp ../../..`, which resolves `am-lang-core`,
`am-imaging`, `am-uix` and `am-jpeg` from the sibling checkouts in the
AmLang workspace rather than cloning them from github.

`assets/image.jpg` (320x200, 4:2:0, quality 85) is copied next to the
built binary. The viewer takes a filename on the command line and falls
back to `image.jpg`, so you can point it at your own photo:

```
cd builds/bin/macos-arm && ./app somephoto.jpg
```

`make run-macos-arm` needs SDL2: `brew install sdl2 sdl2_ttf`.

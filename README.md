# am-jpeg

A JPEG image loading library for AmLang. Decodes JPEG files into
`Am.Imaging.Image`, the same type [am-png](https://github.com/anderskjeldsen/am-imaging-png)
produces, so anything that can already display a PNG can display a JPEG.

## Why this does not wrap libjpeg

am-png wraps libpng, because libpng is there: amiga-gcc ships
`libpng.a`, MorphOS has `png.library`, AROS has `libpng`. libjpeg is
not. Wrapping it would have produced a library that only worked on
macOS and Linux, which is the opposite of the point.

So `src/native-c/libc/Am/Imaging/Jpeg/JpegLoader.c` carries a
self-contained decoder in plain C with no dependency beyond `stdio`,
`stdlib` and `string`. The package declares **no**
`gccAdditionalLibraries` at all, and every platform that
`extends: libc` inherits the one implementation.

## Usage

```aml
import Am.Imaging
import Am.Imaging.Jpeg
import Am.IO

var image = JpegLoader.load(new File("photo.jpg"))
"${image.getWidth()}x${image.getHeight()}".println()
```

The result is always `PixelFormat.ARGB` — JPEG has no palette, and
grayscale is expanded to gray ARGB pixels. The pixels are laid out as
A,R,G,B bytes per pixel, matching am-png's ARGB path, which is the
layout `Am.Uix.Bitmap` hands to `WritePixelArray` as `RECTFMT_ARGB`.

A failed decode throws, with a message naming the reason ("not a JPEG
file (no SOI marker)", "unsupported JPEG: arithmetic, lossless or
hierarchical mode", …). It never returns a silently wrong image.

## What it supports

| | |
| --- | --- |
| Modes | baseline sequential (SOF0), extended sequential (SOF1), progressive (SOF2) |
| Precision | 8-bit |
| Components | 1 (grayscale), 3 (YCbCr, or RGB when the component ids are `'R','G','B'`) |
| Sampling | any factors 1..4, including 4:4:4, 4:2:2, 4:4:0 and 4:2:0 |
| Restart markers | yes (DRI / RSTn) |

Not supported, and reported as an error rather than decoded wrongly:
arithmetic coding, lossless and hierarchical modes, 12-bit precision,
and 4-component CMYK/YCCK.

Chroma upsampling is box replication (pixel doubling), which is what
libjpeg does with `-nosmooth`. libjpeg's default "fancy" triangular
upsampling is slightly smoother on sharp colour edges; box upsampling
was chosen because it costs nothing on a 68k.

## Verification

The decoder was developed against libjpeg as an oracle and is checked
three ways:

- **Output**: 405 generated JPEGs (13 sizes including 1x1, 17x1 and
  deliberately non-multiple-of-16 dimensions; photo / noise / flat
  content; qualities 30–95; 4:4:4, 4:2:2, 4:4:0, 4:2:0, 4:1:1;
  baseline, progressive, optimized-Huffman, restart-marker and
  grayscale variants; both PIL and `cjpeg` as encoders) all decode to
  within **±3 of `djpeg -nosmooth`** per channel, which is IDCT and
  colour-conversion rounding.
- **Robustness**: 1612 truncated and bit-flipped files decode or fail
  cleanly with no AddressSanitizer or UndefinedBehaviorSanitizer
  report. Two real defects were found and fixed this way: an
  over-subscribed Huffman table wrote past the fast-lookup array, and
  the dequantize/IDCT path could overflow a signed int on garbage
  coefficients.
- **Big-endian / 68k**: the m68k build (amiga-gcc 16.2.0, `-O3`) was
  run under Amiberry and produces **byte-identical** output to the
  host for baseline 4:2:0, progressive 4:2:0, baseline 4:4:4,
  grayscale, restart-marker and odd-size inputs. (Worth confirming,
  given that gcc 16 has miscompiled byte-extraction loops in this
  codebase before.)

## Platforms

Build-verified: `amigaos` (m68k, amiga-gcc docker), `morphos-ppc`,
`macos-arm`.

Declared and expected to work, but not built here: `linux-x64`,
`linux-ppc32`, `linux-ppc64`, `nintendo-ppc`, `aros-arm64`. These are
toolchain configuration only — the C is the same file. AROS has no
build target because am-lang-core's own `aros-arm64` build is
currently broken upstream.

On GameCube/Wii (`nintendo-ppc`) the decoder itself compiles, but there
is no filesystem to load a file from, so `JpegLoader.load` will throw
when it cannot open the file.

## Building

```
make build-amigaos      # m68k via the amiga-gcc docker image
make build-morphos      # MorphOS PPC
make build-macos-arm    # dev host
make docs               # API docs into docs/
```

Every target passes `-lpp ..`, so `am-lang-core` and `am-imaging`
resolve from the sibling checkouts in the AmLang workspace instead of
being cloned from github.

## Example

[examples/view-jpeg/](examples/view-jpeg/) loads a JPEG and shows it in
an am-uix window.

## Dependencies

- [am-lang-core](https://github.com/anderskjeldsen/am-lang-core)
- [am-imaging](https://github.com/anderskjeldsen/am-imaging) — provides `Am.Imaging.Image`

# palettegen

C99 CLI for deterministic color palette extraction, image-to-image palette transfer, and 1-bit Xerox dithering. Supports JPEG, PNG, and PPM (P6/P3).

## Build

Dependencies: `gcc`/`cc`, `libjpeg`, `libpng16`, `libm`.

```sh
make
make test
make install   # installs to ~/bin/palettegen (override with PREFIX=...)
```

## Synopsis

```sh
palettegen [options] <palette_image>
palettegen [options] <palette_image> <target_image>
palettegen [options] -t <target_image> -o <out> <palette_image>
palettegen [options] -p <palette_image> -o <out> <target_image>
palettegen -X [options] -o <out.png> <image>
```

## Options

### Palette extraction

| Flag | Default | Description |
| :--- | :--- | :--- |
| `-m <mode>` | `lines` | Sampling mode: `lines` (equal-length seeded lerp lines) or `stride` (coprime golden-ratio pixel stride) |
| `-n <N>` | `256` | Number of unique colors (`2..65536`) |
| `-L <lines>` | `4` | Number of sampling lines in `lines` mode (`1..1024`) |
| `-S <seed>` | `1818` | SplitMix64 PRNG seed for `lines` mode |
| `-s <sort>` | `lum` | Palette sort order: `lum`, `hue`, `sat`, `raw` |
| `-f <fmt>` | `ppm` | Output format: `ppm`, `png`, `jpg`, `hex`, `xc` |
| `-H <height>` | `1` | Output palette LUT height in pixels (`1..4096`) |
| `-o <file>` | stdout | Output path (`.png` and `.jpg`/`.jpeg` auto-select format) |
| `-D <file>` | — | Write debug PNG overlay of sampling lines on palette source |

### Palette transfer and 1-bit Xerox dither

| Flag | Default | Description |
| :--- | :--- | :--- |
| `-t <file>` | — | Target image to recolor with palette from positional `<palette_image>` |
| `-p <file>` | — | Palette source image (positional argument becomes `<target_image>`) |
| `-T <mode>` | `clut` | Transfer mode: `clut` (Rec.709 luma -> 1D LUT) or `rgb` (weighted nearest RGB) |
| `-d <dither>` | `bayer8` | Dithering: `bayer8`, `bayer4`, `fs` (Floyd-Steinberg), `xerox` (1-bit), `none` |
| `-X` | off | Shorthand for `-d xerox` (1-bit B&W on single input; 2-color `pal[0]`/`pal[N-1]` on transfer; writes 1-bit PNG) |
| `-C <float>` | `2.4` | Xerox contrast multiplier (`0..20`) |
| `-B <float>` | `1.1` | Xerox brightness multiplier (`0..10`) |
| `-A` | off | Disable auto-level stretch in `clut` and `xerox` modes |
| `-P <file>` | — | Save extracted palette LUT (`.png`/`.ppm`, height `-H`) alongside transfer output |

### General

| Flag | Description |
| :--- | :--- |
| `-v` | Print telemetry to stderr |
| `-h` | Show usage |

## Examples

```sh
# Extract 256-color 1D PNG LUT and hex list
palettegen -o lut.png source.jpg
palettegen -n 16 -f hex source.jpg

# Transfer palette (luma CLUT + Bayer 8x8 dither)
palettegen -p palette.jpg -o out.png target.jpg
palettegen -n 32 -d bayer4 -H 32 -P strip.png -t target.jpg -o out.png palette.jpg

# Transfer palette (nearest RGB + Floyd-Steinberg, JPEG output)
palettegen -n 64 -T rgb -d fs -p palette.jpg -o out.jpg target.jpg

# 1-bit B&W Xerox dither (1-bit PNG)
palettegen -X -o plate.png photo.jpg
palettegen -X -C 1.35 -B 0.96 -o plate_soft.png photo.jpg

# 1-bit duotone Xerox using darkest/lightest colors from palette image
palettegen -d xerox -p palette.jpg -o duotone.png photo.jpg

# Pipe raw PPM LUT into ImageMagick
palettegen -n 256 palette.jpg | \
  magick target.jpg -colorspace Gray -auto-level \
    -ordered-dither o8x8,256 ppm:- -interpolate Nearest -clut out.png
```

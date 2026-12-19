# palettegen

Zero-bloat C99 nástroj pro deterministickou extrakci **vždy přesně `K` (výchozí 256) unikátních barev** z libovolného obrázku (JPEG, PNG, PPM) do 1D CLUT palety pro ImageMagick.

## Režimy vzorkování (`-m`)

### 1. `lines` (výchozí) — 4 stejnodélkové oracle čáry + lerp + deterministický seed
- Z přenositelného deterministického `SplitMix64` PRNG (`-S <seed>`, výchozí `1818`) vygeneruje **`L` (výchozí `4`) stejně dlouhých čar** (`0.85 * min(W, H)`) rovnoměrně rozmístěných po celém plátně (stratifikované středy i úhly).
- Podél každé čáry lineární interpolací (**lerp**) naseká `K / L` vzorků pixelů (`256 / 4 = 64` vzorků na čáru).
- Přes 2 MiB bitset (`2^24` bitů, `O(1)`) hlídá přesnou unikátnost každé RGB barvy; při duplicitě provede deterministický mikro-posun kolem bodu na čáře (a v krajním případě doplní nesoudělným krokem) — výsledek má **vždy přesně `K` unikátních barev** a pro stejný `-S <seed>` je bitově identický.
- S volbou `-D overlay.png` uloží vizualizaci všech 4 čar a vzorkovaných bodů přímo přes zdrojový obrázek.

### 2. `stride` — nesoudělný lineární krok se zlatým řezem
- Rovnoměrný 1D průchod přes všech `N = W * H` pixelů krokem `step ≈ N / K` splňujícím `gcd(step, N) == 1`, `gcd(step, W) == 1` a `step % W ≈ W / φ`.

## Kompilace, testy a instalace

```sh
make
make test
make install   # nainstaluje do ~/bin/palettegen
```

## Přímý přenos palety z jednoho obrázku na druhý (bez ImageMagick)

```sh
# 1) -t <cíl> <zdroj_palety> (výchozí: CLUT podle jasu + auto-level + Bayer 8×8 dither)
palettegen -v -t cil.jpg -o vystup.png paleta.jpg

# 2) -p <zdroj_palety> <cíl> (alternativní pořadí)
palettegen -p paleta.jpg -o vystup.png cil.jpg

# 3) Dva poziční argumenty: <zdroj_palety> <cíl>
palettegen -o vystup.png paleta.jpg cil.jpg

# Hrubší 16barevný retro Bayer 4×4 dither + uložení proužku palety (-P):
palettegen -n 16 -d bayer4 -H 32 -P strip16.png -t cil.jpg -o vystup16.png paleta.jpg

# Nejbližší RGB remap pro barevné vstupy s Floyd-Steinberg ditheringem a výstupem JPEG:
palettegen -n 64 -T rgb -d fs -t cil.jpg -o vystup.jpg paleta.jpg

# Bez auto-level roztažení jasu (-A) a bez ditheringu (-d none):
palettegen -A -d none -t cil.jpg -o vystup_flat.png paleta.jpg

# Samizdat Xerox 1-bit dither (kontrast 2.4, jas 1.1, unsharp mask + 1-bit Floyd-Steinberg):
# a) Čistá 1-bit černobílá tisková deska (skutečný 1-bit PNG):
palettegen -X -o deska_1bit.png foto.jpg
palettegen -X -C 1.35 -B 0.96 -o jemny_xerox.png foto.jpg

# b) 1-bit duotone Xerox v krajních barvách extrahované palety (inkoust=pal[0], papír=pal[N-1]):
palettegen -d xerox -p paleta.jpg -o duotone_1bit.png foto.jpg
```

## Použití s ImageMagick (`-ordered-dither` + `-clut`)

```sh
# Přímá roura bez dočasných souborů (4 oracle čáry, seed 1818, 256 barev):
palettegen -S 1818 -n 256 paleta.jpg | \
  magick vstup.jpg -colorspace Gray -auto-level \
    -ordered-dither o8x8,256 \
    ppm:- -interpolate Nearest -clut \
    vystup.png

# Uložení 256×1 PNG LUT, náhledového proužku 256×32 a debug náhledu 4 čar:
palettegen -v -S 1818 -L 4 -n 256 -D oracle_lines.png -o lut256.png paleta.jpg
palettegen -S 1818 -L 4 -n 256 -H 32 -o strip256.png paleta.jpg

# Alternativní seed nebo režim stride (zlatý řez):
palettegen -S 42 -n 256 paleta.jpg > lut_s42.ppm
palettegen -m stride -n 256 paleta.jpg > lut_stride.ppm

# Export jako ImageMagick xc:'#rrggbb' argumenty:
palettegen -m stride -n 11 -f xc paleta.jpg
```

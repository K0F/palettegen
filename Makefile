CC      ?= gcc
CFLAGS  ?= -O3 -Wall -Wextra -std=c99
LDFLAGS ?=
LDLIBS  := -ljpeg -lpng16 -lm

PREFIX  ?= $(HOME)
BINDIR  := $(PREFIX)/bin

.PHONY: all clean install test

all: palettegen

palettegen: palettegen.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: palettegen
	install -d $(BINDIR)
	install -m 755 palettegen $(BINDIR)/palettegen

test: palettegen
	@set -eu; \
	TMP=$$(mktemp -d); trap 'rm -rf "$$TMP"' EXIT; \
	awk 'BEGIN { printf "P3\n128 128\n255\n"; for(y=0;y<128;y++) for(x=0;x<128;x++) printf "%d %d %d\n", (x*2)%256, (y*2)%256, ((x+y)*3)%256 }' > "$$TMP/grad.ppm"; \
	awk 'BEGIN { printf "P3\n16 16\n255\n"; for(i=0;i<256;i++) { v=(i%4)*80; printf "%d %d %d\n", v, v, v } }' > "$$TMP/low4.ppm"; \
	./palettegen -v -m lines -L 4 -S 1818 -n 256 -D "$$TMP/dbg.png" -o "$$TMP/l1.png" "$$TMP/grad.ppm"; \
	./palettegen -m lines -L 4 -S 1818 -n 256 -o "$$TMP/l2.png" "$$TMP/grad.ppm"; \
	cmp -s "$$TMP/l1.png" "$$TMP/l2.png" || { echo "FAIL: lines mode not deterministic"; exit 1; }; \
	./palettegen -v -m stride -n 256 -o "$$TMP/s1.png" "$$TMP/grad.ppm"; \
	./palettegen -v -m lines -S 1818 -n 256 -o "$$TMP/low_out.png" "$$TMP/low4.ppm" 2>/dev/null; \
	C_L=$$(identify -format "%k" "$$TMP/l1.png"); \
	C_S=$$(identify -format "%k" "$$TMP/s1.png"); \
	W_LOW=$$(identify -format "%w" "$$TMP/low_out.png"); \
	HEX_N=$$(./palettegen -m lines -S 1818 -n 256 -f hex "$$TMP/grad.ppm" | sort -u | wc -l); \
	XC_N=$$(./palettegen -m stride -n 11 -f xc "$$TMP/grad.ppm" | wc -w); \
	echo "TEST lines=$$C_L stride=$$C_S hex_unique=$$HEX_N xc11=$$XC_N low4_width=$$W_LOW"; \
	test "$$C_L" -eq 256 && test "$$C_S" -eq 256 && test "$$HEX_N" -eq 256 && test "$$XC_N" -eq 11 && test "$$W_LOW" -eq 256; \
	./palettegen -v -n 16 -T clut -d bayer8 -P "$$TMP/pal16.png" -t "$$TMP/low4.ppm" -o "$$TMP/xfer_clut.png" "$$TMP/grad.ppm"; \
	./palettegen -n 16 -T clut -d bayer8 -p "$$TMP/grad.ppm" -o "$$TMP/xfer_clut2.png" "$$TMP/low4.ppm"; \
	cmp -s "$$TMP/xfer_clut.png" "$$TMP/xfer_clut2.png" || { echo "FAIL: -t and -p transfer outputs differ"; exit 1; }; \
	./palettegen -n 16 -T clut -d bayer8 -o "$$TMP/xfer_pos.png" "$$TMP/grad.ppm" "$$TMP/low4.ppm"; \
	cmp -s "$$TMP/xfer_clut.png" "$$TMP/xfer_pos.png" || { echo "FAIL: positional transfer output differs"; exit 1; }; \
	./palettegen -n 16 -T clut -d fs -A -t "$$TMP/grad.ppm" -o "$$TMP/xfer_fs.png" "$$TMP/grad.ppm"; \
	./palettegen -n 16 -T rgb -d bayer4 -t "$$TMP/grad.ppm" -o "$$TMP/xfer_rgb.png" "$$TMP/grad.ppm"; \
	./palettegen -n 16 -T rgb -d fs -t "$$TMP/grad.ppm" -o "$$TMP/xfer_rgbfs.jpg" "$$TMP/grad.ppm"; \
	C_XCLUT=$$(identify -format "%k" "$$TMP/xfer_clut.png"); \
	C_XRGB=$$(identify -format "%k" "$$TMP/xfer_rgb.png"); \
	W_P16=$$(identify -format "%w" "$$TMP/pal16.png"); \
	D_JPG=$$(identify -format "%wx%h" "$$TMP/xfer_rgbfs.jpg"); \
	echo "TEST xfer_clut_colors=$$C_XCLUT xfer_rgb_colors=$$C_XRGB pal16_w=$$W_P16 jpg_dim=$$D_JPG"; \
	test "$$C_XCLUT" -le 16 && test "$$C_XRGB" -le 16 && test "$$W_P16" -eq 16 && test "$$D_JPG" = "128x128"; \
	./palettegen -v -X -o "$$TMP/xerox_bw.png" "$$TMP/grad.ppm"; \
	./palettegen -v -d xerox -C 1.8 -B 1.0 -p "$$TMP/grad.ppm" -o "$$TMP/xerox_duo.png" "$$TMP/grad.ppm"; \
	C_XBW=$$(identify -format "%k" "$$TMP/xerox_bw.png"); \
	D_XBW=$$(identify -format "%z" "$$TMP/xerox_bw.png"); \
	C_XDUO=$$(identify -format "%k" "$$TMP/xerox_duo.png"); \
	echo "TEST xerox_bw_colors=$$C_XBW xerox_bw_depth=$$D_XBW xerox_duo_colors=$$C_XDUO"; \
	test "$$C_XBW" -le 2 && test "$$D_XBW" -eq 1 && test "$$C_XDUO" -le 2; \
	echo "ALL TESTS PASSED"

clean:
	rm -f palettegen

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
	echo "ALL TESTS PASSED"

clean:
	rm -f palettegen

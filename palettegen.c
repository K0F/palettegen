/*
 * palettegen.c - Zero-bloat C99 deterministic palette extractor
 *
 * Modes (-m):
 *   lines  (default): Generates L (default 4) equal-length deterministic
 *          random lines across the image from a fixed seed (-S) and linearly
 *          interpolates (lerp) K (default 256) pixel samples along them.
 *          Duplicate RGB hits are resolved deterministically by expanding
 *          locally around the sample point (and coprime fallback if needed)
 *          so the palette ALWAYS yields exactly K unique colors.
 *   stride: Uniform coprime golden-ratio linear stride over all W*H pixels
 *          (gcd(step, N) == 1, gcd(step, W) == 1, step % W ~= W / phi).
 *
 * Native input:  JPEG (libjpeg), PNG (libpng), PPM (P6/P3)
 * Output:        PPM (P6, default stdout), PNG, hex (#rrggbb), xc (ImageMagick)
 * Debug overlay: -D <file.png> draws the sampled lines & points onto a copy
 *                of the source image for visual inspection.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <jpeglib.h>
#include <png.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    uint8_t r, g, b;
} RGB;

typedef struct {
    uint8_t *rgb;
    size_t w, h;
} Image;

typedef struct {
    double x0, y0, x1, y1;
} Line2D;

typedef enum {
    MODE_LINES = 0,
    MODE_STRIDE
} SampleMode;

typedef enum {
    SORT_LUM = 0,
    SORT_HUE,
    SORT_SAT,
    SORT_RAW
} SortMode;

typedef enum {
    FMT_PPM = 0,
    FMT_PNG,
    FMT_JPG,
    FMT_HEX,
    FMT_XC
} OutFmt;

typedef enum {
    TRANSFER_CLUT = 0,
    TRANSFER_RGB
} TransferMode;

typedef enum {
    DITHER_BAYER8 = 0,
    DITHER_BAYER4,
    DITHER_FS,
    DITHER_XEROX,
    DITHER_NONE
} DitherMode;

/* --- Deterministic SplitMix64 PRNG (portable, identical across platforms) --- */

static uint64_t rng_next(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static double rng_unit(uint64_t *state) {
    return (double)(rng_next(state) >> 11) * (1.0 / 9007199254740992.0);
}

static size_t gcd_sz(size_t a, size_t b) {
    while (b != 0) {
        size_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static void die(const char *msg) {
    fprintf(stderr, "palettegen: %s\n", msg);
    exit(1);
}

/* --- Image loaders --- */

static int load_jpeg(FILE *fp, Image *img) {
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    img->w = cinfo.output_width;
    img->h = cinfo.output_height;
    size_t row_stride = img->w * 3;
    img->rgb = malloc(img->h * row_stride);
    if (!img->rgb) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = img->rgb + (size_t)cinfo.output_scanline * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return 0;
}

static int load_png(FILE *fp, Image *img) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return -1;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        return -1;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, NULL);
        free(img->rgb);
        img->rgb = NULL;
        return -1;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    png_uint_32 w = png_get_image_width(png, info);
    png_uint_32 h = png_get_image_height(png, info);
    png_byte color_type = png_get_color_type(png, info);
    png_byte bit_depth = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_strip_alpha(png);

    png_read_update_info(png, info);

    img->w = w;
    img->h = h;
    size_t row_stride = img->w * 3;
    img->rgb = malloc(img->h * row_stride);
    png_bytep *rows = malloc(img->h * sizeof(png_bytep));
    if (!img->rgb || !rows) {
        free(rows);
        free(img->rgb);
        img->rgb = NULL;
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }
    for (size_t y = 0; y < img->h; y++)
        rows[y] = img->rgb + y * row_stride;

    png_read_image(png, rows);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    return 0;
}

static int ppm_next_int(FILE *fp, int *out) {
    int c;
    while ((c = fgetc(fp)) != EOF) {
        if (isspace(c)) continue;
        if (c == '#') {
            while ((c = fgetc(fp)) != EOF && c != '\n') {}
            continue;
        }
        ungetc(c, fp);
        return fscanf(fp, "%d", out) == 1 ? 0 : -1;
    }
    return -1;
}

static int load_ppm(FILE *fp, Image *img) {
    int magic1 = fgetc(fp);
    int magic2 = fgetc(fp);
    if (magic1 != 'P' || (magic2 != '6' && magic2 != '3')) return -1;

    int w, h, maxv;
    if (ppm_next_int(fp, &w) < 0 || ppm_next_int(fp, &h) < 0 || ppm_next_int(fp, &maxv) < 0)
        return -1;
    if (w <= 0 || h <= 0 || maxv <= 0 || maxv > 255) return -1;

    img->w = (size_t)w;
    img->h = (size_t)h;
    size_t nbytes = img->w * img->h * 3;
    img->rgb = malloc(nbytes);
    if (!img->rgb) return -1;

    if (magic2 == '6') {
        fgetc(fp);
        if (fread(img->rgb, 1, nbytes, fp) != nbytes) {
            free(img->rgb);
            img->rgb = NULL;
            return -1;
        }
    } else {
        for (size_t i = 0; i < nbytes; i++) {
            int v;
            if (ppm_next_int(fp, &v) < 0) {
                free(img->rgb);
                img->rgb = NULL;
                return -1;
            }
            img->rgb[i] = (uint8_t)((v * 255) / maxv);
        }
    }
    return 0;
}

static int load_image(const char *path, Image *img) {
    memset(img, 0, sizeof(*img));
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "palettegen: cannot open '%s': %s\n", path, strerror(errno));
        return -1;
    }

    uint8_t sig[8] = {0};
    size_t got = fread(sig, 1, sizeof(sig), fp);
    rewind(fp);

    int rc = -1;
    if (got >= 2 && sig[0] == 0xFF && sig[1] == 0xD8) {
        rc = load_jpeg(fp, img);
    } else if (got >= 8 && png_sig_cmp(sig, 0, 8) == 0) {
        rc = load_png(fp, img);
    } else if (got >= 2 && sig[0] == 'P' && (sig[1] == '6' || sig[1] == '3')) {
        rc = load_ppm(fp, img);
    } else {
        fprintf(stderr, "palettegen: unsupported image format in '%s' (expected JPEG, PNG, or PPM)\n", path);
    }

    fclose(fp);
    return rc;
}

/* --- 24-bit RGB bitset helpers (2 MiB, O(1)) --- */

static inline int seen_try_add(uint8_t *seen, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t key = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    size_t byte_i = key >> 3;
    uint8_t mask = (uint8_t)(1u << (key & 7u));
    if (seen[byte_i] & mask) return 0;
    seen[byte_i] |= mask;
    return 1;
}

static size_t choose_coprime_golden_step(size_t w, size_t n, size_t k) {
    if (n <= 1) return 1;
    size_t base = n / k;
    if (base < 1) base = 1;

    double target_x = (double)w * 0.6180339887498949;
    size_t lo = (base > w) ? (base - w) : 1;
    size_t hi = (base + w < n) ? (base + w) : (n - 1);

    size_t best = 0;
    double best_score = 1e30;

    for (size_t s = lo; s <= hi; s++) {
        if (gcd_sz(s, n) != 1) continue;
        if (w > 1 && gcd_sz(s, w) != 1) continue;
        double dx = fabs((double)(s % w) - target_x);
        double dy = fabs((double)s - (double)base) / (double)(w > 0 ? w : 1);
        double score = dx + 0.15 * dy;
        if (score < best_score) {
            best_score = score;
            best = s;
        }
    }
    if (best != 0) return best;

    for (size_t d = 0; d < n; d++) {
        if (base >= d + 1 && gcd_sz(base - d, n) == 1) return base - d;
        if (base + d < n && gcd_sz(base + d, n) == 1) return base + d;
    }
    return 1;
}

/* --- Mode 1: Equal-length deterministic oracle lines + lerp sampling --- */

static int try_spiral_unique(const Image *img, uint8_t *seen,
                             int cx, int cy, int max_rad, RGB *out) {
    int w = (int)img->w;
    int h = (int)img->h;

    if (cx < 0) cx = 0;
    if (cx >= w) cx = w - 1;
    if (cy < 0) cy = 0;
    if (cy >= h) cy = h - 1;

    const uint8_t *p = img->rgb + ((size_t)cy * img->w + (size_t)cx) * 3;
    if (seen_try_add(seen, p[0], p[1], p[2])) {
        out->r = p[0]; out->g = p[1]; out->b = p[2];
        return 1;
    }

    /* Expand deterministically around (cx, cy) staying right on/near the line */
    for (int rad = 1; rad <= max_rad; rad++) {
        for (int dy = -rad; dy <= rad; dy++) {
            int y = cy + dy;
            if (y < 0 || y >= h) continue;
            for (int dx = -rad; dx <= rad; dx++) {
                if (abs(dx) != rad && abs(dy) != rad) continue;
                int x = cx + dx;
                if (x < 0 || x >= w) continue;
                p = img->rgb + ((size_t)y * img->w + (size_t)x) * 3;
                if (seen_try_add(seen, p[0], p[1], p[2])) {
                    out->r = p[0]; out->g = p[1]; out->b = p[2];
                    return 1;
                }
            }
        }
    }
    return 0;
}

static size_t sample_lines(const Image *img, size_t k, size_t nlines,
                           uint64_t seed, RGB *out, Line2D *lines_out,
                           double *out_len) {
    uint64_t rng = seed;
    double w = (double)img->w;
    double h = (double)img->h;
    double min_dim = (w < h) ? w : h;

    /* All L oracle lines have the exact same length */
    double line_len = (min_dim > 4.0) ? (0.85 * (min_dim - 1.0)) : (min_dim - 1.0);
    if (line_len < 1.0) line_len = 1.0;
    *out_len = line_len;

    /* Distribute line centers evenly across the image while keeping deterministic angles */
    size_t grid_cols = (nlines == 4) ? 2 : (size_t)ceil(sqrt((double)nlines));
    size_t grid_rows = (nlines + grid_cols - 1) / grid_cols;

    for (size_t l = 0; l < nlines; l++) {
        /* Stratified angle + jitter so lines cut across different orientations */
        double theta = ((double)l + rng_unit(&rng)) * (M_PI / (double)nlines);
        double half_dx = 0.5 * line_len * fabs(cos(theta));
        double half_dy = 0.5 * line_len * fabs(sin(theta));

        double xmin = half_dx;
        double xmax = (w - 1.0) - half_dx;
        double ymin = half_dy;
        double ymax = (h - 1.0) - half_dy;
        if (xmax < xmin) xmin = xmax = 0.5 * (w - 1.0);
        if (ymax < ymin) ymin = ymax = 0.5 * (h - 1.0);

        /* Stratified center cell for even coverage across the entire canvas */
        size_t gx = l % grid_cols;
        size_t gy = l / grid_cols;
        double u = ((double)gx + rng_unit(&rng)) / (double)grid_cols;
        double v = ((double)gy + rng_unit(&rng)) / (double)grid_rows;
        if (u > 1.0) u = 1.0;
        if (v > 1.0) v = 1.0;

        double cx = xmin + u * (xmax - xmin);
        double cy = ymin + v * (ymax - ymin);
        double dx = 0.5 * line_len * cos(theta);
        double dy = 0.5 * line_len * sin(theta);

        lines_out[l].x0 = cx - dx;
        lines_out[l].y0 = cy - dy;
        lines_out[l].x1 = cx + dx;
        lines_out[l].y1 = cy + dy;
    }

    uint8_t *seen = calloc(1u << 21, 1);
    if (!seen) die("out of memory allocating RGB bitset");

    size_t count = 0;
    size_t base_per_line = k / nlines;
    size_t rem = k % nlines;

    for (size_t l = 0; l < nlines && count < k; l++) {
        size_t m = base_per_line + (l < rem ? 1 : 0);
        Line2D ln = lines_out[l];
        for (size_t j = 0; j < m && count < k; j++) {
            double t = (m > 1) ? ((double)j / (double)(m - 1)) : 0.5;
            double fx = ln.x0 + t * (ln.x1 - ln.x0);
            double fy = ln.y0 + t * (ln.y1 - ln.y0);
            int ix = (int)llround(fx);
            int iy = (int)llround(fy);
            if (try_spiral_unique(img, seen, ix, iy, 12, &out[count])) {
                count++;
            }
        }
    }

    /* If any line points couldn't find a local unique color within radius 12,
     * finish deterministically with a coprime stride over the full image */
    if (count < k) {
        size_t n = img->w * img->h;
        size_t step = choose_coprime_golden_step(img->w, n, k);
        size_t idx = (size_t)(rng_next(&rng) % n);
        for (size_t t = 0; t < n && count < k; t++) {
            const uint8_t *p = img->rgb + idx * 3;
            if (seen_try_add(seen, p[0], p[1], p[2])) {
                out[count].r = p[0];
                out[count].g = p[1];
                out[count].b = p[2];
                count++;
            }
            idx += step;
            if (idx >= n) idx -= n;
        }
    }

    free(seen);
    return count;
}

/* --- Mode 2: Uniform coprime golden-ratio stride sampling --- */

static size_t sample_stride(const Image *img, size_t k, RGB *out,
                            size_t *out_step, size_t *out_visited) {
    size_t n = img->w * img->h;
    size_t step = choose_coprime_golden_step(img->w, n, k);
    *out_step = step;

    uint8_t *seen = calloc(1u << 21, 1);
    if (!seen) die("out of memory allocating RGB bitset");

    size_t idx = (step / 2) % n;
    size_t count = 0;
    size_t visited = 0;

    for (; visited < n && count < k; visited++) {
        const uint8_t *p = img->rgb + idx * 3;
        if (seen_try_add(seen, p[0], p[1], p[2])) {
            out[count].r = p[0];
            out[count].g = p[1];
            out[count].b = p[2];
            count++;
        }
        idx += step;
        if (idx >= n) idx -= n;
    }

    free(seen);
    *out_visited = visited;
    return count;
}

/* --- Debug overlay drawing (lines + sample ticks on source image) --- */

static void draw_pixel(uint8_t *buf, size_t w, size_t h, int x, int y,
                       uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || y < 0 || (size_t)x >= w || (size_t)y >= h) return;
    uint8_t *p = buf + ((size_t)y * w + (size_t)x) * 3;
    p[0] = r; p[1] = g; p[2] = b;
}

static void draw_line_thick(uint8_t *buf, size_t w, size_t h, Line2D ln,
                            uint8_t r, uint8_t g, uint8_t b) {
    double dx = ln.x1 - ln.x0;
    double dy = ln.y1 - ln.y0;
    int steps = (int)ceil(hypot(dx, dy) * 2.0);
    if (steps < 1) steps = 1;
    for (int i = 0; i <= steps; i++) {
        double t = (double)i / (double)steps;
        int x = (int)llround(ln.x0 + t * dx);
        int y = (int)llround(ln.y0 + t * dy);
        /* 1px black outline + bright core for visibility on any background */
        for (int oy = -2; oy <= 2; oy++)
            for (int ox = -2; ox <= 2; ox++)
                if (ox*ox + oy*oy <= 4)
                    draw_pixel(buf, w, h, x + ox, y + oy, 16, 16, 16);
    }
    for (int i = 0; i <= steps; i++) {
        double t = (double)i / (double)steps;
        int x = (int)llround(ln.x0 + t * dx);
        int y = (int)llround(ln.y0 + t * dy);
        draw_pixel(buf, w, h, x, y, r, g, b);
        draw_pixel(buf, w, h, x + 1, y, r, g, b);
        draw_pixel(buf, w, h, x, y + 1, r, g, b);
    }
}

static int write_png_buf(FILE *fp, const uint8_t *rgb, size_t w, size_t h) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return -1;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        return -1;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return -1;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    for (size_t y = 0; y < h; y++)
        png_write_row(png, (png_bytep)(rgb + y * w * 3));

    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    return 0;
}

static int write_debug_overlay(const char *path, const Image *img,
                               const Line2D *lines, size_t nlines, size_t k) {
    size_t nbytes = img->w * img->h * 3;
    uint8_t *copy = malloc(nbytes);
    if (!copy) return -1;
    memcpy(copy, img->rgb, nbytes);

    static const uint8_t col[4][3] = {
        {255, 80, 80},
        {80, 255, 120},
        {80, 190, 255},
        {255, 220, 60}
    };

    size_t base_per_line = k / nlines;
    size_t rem = k % nlines;

    for (size_t l = 0; l < nlines; l++) {
        const uint8_t *c = col[l % 4];
        draw_line_thick(copy, img->w, img->h, lines[l], c[0], c[1], c[2]);
        size_t m = base_per_line + (l < rem ? 1 : 0);
        for (size_t j = 0; j < m; j++) {
            double t = (m > 1) ? ((double)j / (double)(m - 1)) : 0.5;
            int x = (int)llround(lines[l].x0 + t * (lines[l].x1 - lines[l].x0));
            int y = (int)llround(lines[l].y0 + t * (lines[l].y1 - lines[l].y0));
            draw_pixel(copy, img->w, img->h, x, y, 255, 255, 255);
        }
    }

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(copy);
        return -1;
    }
    int rc = write_png_buf(fp, copy, img->w, img->h);
    fclose(fp);
    free(copy);
    return rc;
}

/* --- Sorting comparators --- */

static uint32_t rgb_lum(RGB c) {
    return 2126u * c.r + 7152u * c.g + 722u * c.b;
}

static void rgb_to_hsv(RGB c, float *h, float *s, float *v) {
    float r = c.r / 255.0f, g = c.g / 255.0f, b = c.b / 255.0f;
    float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    float d = mx - mn;
    *v = mx;
    *s = (mx > 0.0f) ? (d / mx) : 0.0f;
    if (d == 0.0f) *h = 0.0f;
    else if (mx == r) *h = fmodf((g - b) / d + 6.0f, 6.0f);
    else if (mx == g) *h = (b - r) / d + 2.0f;
    else *h = (r - g) / d + 4.0f;
}

static int cmp_lum(const void *a, const void *b) {
    const RGB *x = a, *y = b;
    uint32_t lx = rgb_lum(*x), ly = rgb_lum(*y);
    if (lx != ly) return (lx < ly) ? -1 : 1;
    uint32_t kx = ((uint32_t)x->r << 16) | ((uint32_t)x->g << 8) | x->b;
    uint32_t ky = ((uint32_t)y->r << 16) | ((uint32_t)y->g << 8) | y->b;
    return (kx < ky) ? -1 : (kx > ky);
}

static int cmp_hue(const void *a, const void *b) {
    float hx, sx, vx, hy, sy, vy;
    rgb_to_hsv(*(const RGB *)a, &hx, &sx, &vx);
    rgb_to_hsv(*(const RGB *)b, &hy, &sy, &vy);
    if (hx != hy) return (hx < hy) ? -1 : 1;
    return cmp_lum(a, b);
}

static int cmp_sat(const void *a, const void *b) {
    float hx, sx, vx, hy, sy, vy;
    rgb_to_hsv(*(const RGB *)a, &hx, &sx, &vx);
    rgb_to_hsv(*(const RGB *)b, &hy, &sy, &vy);
    if (sx != sy) return (sx < sy) ? -1 : 1;
    return cmp_lum(a, b);
}

/* --- Output writers --- */

static int write_ppm(FILE *fp, const RGB *pal, size_t k, size_t height) {
    if (fprintf(fp, "P6\n%zu %zu\n255\n", k, height) < 0) return -1;
    for (size_t y = 0; y < height; y++) {
        if (fwrite(pal, sizeof(RGB), k, fp) != k) return -1;
    }
    return 0;
}

static int write_png_pal(FILE *fp, const RGB *pal, size_t k, size_t height) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return -1;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        return -1;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return -1;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)k, (png_uint_32)height, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    png_bytep row = (png_bytep)pal;
    for (size_t y = 0; y < height; y++)
        png_write_row(png, row);

    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    return 0;
}

static int ends_with_ci(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    s += ls - lf;
    for (size_t i = 0; i < lf; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)suf[i])) return 0;
    }
    return 1;
}

static int write_ppm_buf(FILE *fp, const uint8_t *rgb, size_t w, size_t h) {
    if (fprintf(fp, "P6\n%zu %zu\n255\n", w, h) < 0) return -1;
    size_t nbytes = w * h * 3;
    return (fwrite(rgb, 1, nbytes, fp) == nbytes) ? 0 : -1;
}

static int write_jpeg_buf(FILE *fp, const uint8_t *rgb, size_t w, size_t h, int quality) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    size_t row_stride = w * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * row_stride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return 0;
}

/* --- Palette transfer (CLUT luma-mapped and nearest-RGB remapping) --- */

static const uint8_t BAYER8[8][8] = {
    { 0, 32,  8, 40,  2, 34, 10, 42},
    {48, 16, 56, 24, 50, 18, 58, 26},
    {12, 44,  4, 36, 14, 46,  6, 38},
    {60, 28, 52, 20, 62, 30, 54, 22},
    { 3, 35, 11, 43,  1, 33,  9, 41},
    {51, 19, 59, 27, 49, 17, 57, 25},
    {15, 47,  7, 39, 13, 45,  5, 37},
    {63, 31, 55, 23, 61, 29, 53, 21}
};

static const uint8_t BAYER4[4][4] = {
    { 0,  8,  2, 10},
    {12,  4, 14,  6},
    { 3, 11,  1,  9},
    {15,  7, 13,  5}
};

static inline double bayer_offset(size_t x, size_t y, DitherMode dm) {
    if (dm == DITHER_BAYER8) return ((double)BAYER8[y & 7][x & 7] + 0.5) / 64.0 - 0.5;
    if (dm == DITHER_BAYER4) return ((double)BAYER4[y & 3][x & 3] + 0.5) / 16.0 - 0.5;
    return 0.0;
}

static inline int clamp_i(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline size_t nearest_palette_rgb(int r, int g, int b, const RGB *pal, size_t k) {
    size_t best = 0;
    uint64_t best_d = UINT64_MAX;
    for (size_t i = 0; i < k; i++) {
        int dr = r - (int)pal[i].r;
        int dg = g - (int)pal[i].g;
        int db = b - (int)pal[i].b;
        /* Perceptually weighted RGB distance (Rec.601 approx) */
        uint64_t d = (uint64_t)(2 * dr * dr + 4 * dg * dg + 3 * db * db);
        if (d < best_d) {
            best_d = d;
            best = i;
            if (d == 0) break;
        }
    }
    return best;
}

static uint8_t *transfer_clut(const Image *target, const RGB *pal, size_t k,
                              DitherMode dither, int auto_level) {
    size_t w = target->w, h = target->h;
    size_t n = w * h;
    uint8_t *out = malloc(n * 3);
    if (!out) die("out of memory allocating transfer output");

    /* Compute Rec.709 luma range for optional auto-level */
    uint32_t min_l = UINT32_MAX, max_l = 0;
    if (auto_level) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t *p = target->rgb + i * 3;
            uint32_t l = 2126u * p[0] + 7152u * p[1] + 722u * p[2];
            if (l < min_l) min_l = l;
            if (l > max_l) max_l = l;
        }
    } else {
        min_l = 0;
        max_l = 2550000u;
    }
    double denom = (max_l > min_l) ? (double)(max_l - min_l) : 1.0;
    double scale = (double)(k - 1);

    if (dither == DITHER_FS) {
        double *err_cur = calloc(w + 2, sizeof(double));
        double *err_nxt = calloc(w + 2, sizeof(double));
        if (!err_cur || !err_nxt) die("out of memory allocating dither buffer");

        for (size_t y = 0; y < h; y++) {
            memset(err_nxt, 0, (w + 2) * sizeof(double));
            for (size_t x = 0; x < w; x++) {
                size_t idx_px = y * w + x;
                const uint8_t *p = target->rgb + idx_px * 3;
                uint32_t l = 2126u * p[0] + 7152u * p[1] + 722u * p[2];
                double norm = (max_l > min_l) ? ((double)(l - min_l) / denom) : 0.0;
                double val = norm * scale + err_cur[x + 1];
                int pi = clamp_i((int)floor(val + 0.5), 0, (int)(k - 1));
                double err = val - (double)pi;

                err_cur[x + 2] += err * (7.0 / 16.0);
                err_nxt[x]     += err * (3.0 / 16.0);
                err_nxt[x + 1] += err * (5.0 / 16.0);
                err_nxt[x + 2] += err * (1.0 / 16.0);

                out[idx_px * 3 + 0] = pal[pi].r;
                out[idx_px * 3 + 1] = pal[pi].g;
                out[idx_px * 3 + 2] = pal[pi].b;
            }
            double *tmp = err_cur;
            err_cur = err_nxt;
            err_nxt = tmp;
        }
        free(err_cur);
        free(err_nxt);
    } else {
        for (size_t y = 0; y < h; y++) {
            for (size_t x = 0; x < w; x++) {
                size_t idx_px = y * w + x;
                const uint8_t *p = target->rgb + idx_px * 3;
                uint32_t l = 2126u * p[0] + 7152u * p[1] + 722u * p[2];
                double norm = (max_l > min_l) ? ((double)(l - min_l) / denom) : 0.0;
                double val = norm * scale + bayer_offset(x, y, dither);
                int pi = clamp_i((int)floor(val + 0.5), 0, (int)(k - 1));

                out[idx_px * 3 + 0] = pal[pi].r;
                out[idx_px * 3 + 1] = pal[pi].g;
                out[idx_px * 3 + 2] = pal[pi].b;
            }
        }
    }
    return out;
}

static uint8_t *transfer_rgb(const Image *target, const RGB *pal, size_t k,
                             DitherMode dither) {
    size_t w = target->w, h = target->h;
    size_t n = w * h;
    uint8_t *out = malloc(n * 3);
    if (!out) die("out of memory allocating transfer output");

    if (dither == DITHER_FS) {
        double *err_cur = calloc((w + 2) * 3, sizeof(double));
        double *err_nxt = calloc((w + 2) * 3, sizeof(double));
        if (!err_cur || !err_nxt) die("out of memory allocating dither buffer");

        for (size_t y = 0; y < h; y++) {
            memset(err_nxt, 0, (w + 2) * 3 * sizeof(double));
            for (size_t x = 0; x < w; x++) {
                size_t idx_px = y * w + x;
                const uint8_t *p = target->rgb + idx_px * 3;
                double rf = (double)p[0] + err_cur[(x + 1) * 3 + 0];
                double gf = (double)p[1] + err_cur[(x + 1) * 3 + 1];
                double bf = (double)p[2] + err_cur[(x + 1) * 3 + 2];
                int ri = clamp_i((int)lround(rf), 0, 255);
                int gi = clamp_i((int)lround(gf), 0, 255);
                int bi = clamp_i((int)lround(bf), 0, 255);

                size_t pi = nearest_palette_rgb(ri, gi, bi, pal, k);
                double er = rf - (double)pal[pi].r;
                double eg = gf - (double)pal[pi].g;
                double eb = bf - (double)pal[pi].b;

                const size_t offs[4] = { x + 2, x, x + 1, x + 2 };
                const double wts[4]  = { 7.0/16.0, 3.0/16.0, 5.0/16.0, 1.0/16.0 };
                double *rows[4]      = { err_cur, err_nxt, err_nxt, err_nxt };
                for (int q = 0; q < 4; q++) {
                    rows[q][offs[q] * 3 + 0] += er * wts[q];
                    rows[q][offs[q] * 3 + 1] += eg * wts[q];
                    rows[q][offs[q] * 3 + 2] += eb * wts[q];
                }

                out[idx_px * 3 + 0] = pal[pi].r;
                out[idx_px * 3 + 1] = pal[pi].g;
                out[idx_px * 3 + 2] = pal[pi].b;
            }
            double *tmp = err_cur;
            err_cur = err_nxt;
            err_nxt = tmp;
        }
        free(err_cur);
        free(err_nxt);
    } else {
        double spread = 255.0 / cbrt((double)k);
        for (size_t y = 0; y < h; y++) {
            for (size_t x = 0; x < w; x++) {
                size_t idx_px = y * w + x;
                const uint8_t *p = target->rgb + idx_px * 3;
                double off = bayer_offset(x, y, dither) * spread;
                int ri = clamp_i((int)lround((double)p[0] + off), 0, 255);
                int gi = clamp_i((int)lround((double)p[1] + off), 0, 255);
                int bi = clamp_i((int)lround((double)p[2] + off), 0, 255);
                size_t pi = nearest_palette_rgb(ri, gi, bi, pal, k);

                out[idx_px * 3 + 0] = pal[pi].r;
                out[idx_px * 3 + 1] = pal[pi].g;
                out[idx_px * 3 + 2] = pal[pi].b;
            }
        }
    }
    return out;
}

static int write_png_1bit(FILE *fp, const uint8_t *bits, size_t w, size_t h,
                          RGB ink, RGB paper) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return -1;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        return -1;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return -1;
    }

    int is_bw = (ink.r == 0 && ink.g == 0 && ink.b == 0 &&
                 paper.r == 255 && paper.g == 255 && paper.b == 255);

    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 1,
                 is_bw ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_PALETTE,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);

    if (!is_bw) {
        png_color plte[2];
        plte[0].red = ink.r;   plte[0].green = ink.g;   plte[0].blue = ink.b;
        plte[1].red = paper.r; plte[1].green = paper.g; plte[1].blue = paper.b;
        png_set_PLTE(png, info, plte, 2);
    }

    png_write_info(png, info);

    size_t row_bytes = (w + 7) / 8;
    uint8_t *row = malloc(row_bytes);
    if (!row) {
        png_destroy_write_struct(&png, &info);
        return -1;
    }

    for (size_t y = 0; y < h; y++) {
        memset(row, 0, row_bytes);
        const uint8_t *src = bits + y * w;
        for (size_t x = 0; x < w; x++) {
            if (src[x]) row[x >> 3] |= (uint8_t)(0x80u >> (x & 7u));
        }
        png_write_row(png, row);
    }

    free(row);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    return 0;
}

static inline double clamp_d(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/*
 * Samizdat Xerox 1-bit dither engine:
 *   Rec.709 luma -> optional auto-level -> brightness & contrast burn ->
 *   5-tap Gaussian unsharp mask (amount 1.8, threshold 3) ->
 *   1-bit Floyd-Steinberg error diffusion (0 = ink, 1 = paper).
 */
static uint8_t *xerox_1bit_mask(const Image *target, int auto_level,
                                double contrast, double brightness) {
    size_t w = target->w, h = target->h;
    size_t n = w * h;
    float *lum = malloc(n * sizeof(float));
    float *tmp = malloc(n * sizeof(float));
    float *blur = malloc(n * sizeof(float));
    uint8_t *bits = malloc(n);
    if (!lum || !tmp || !blur || !bits)
        die("out of memory allocating xerox 1-bit buffers");

    double min_l = 255.0, max_l = 0.0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = target->rgb + i * 3;
        double l = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
        lum[i] = (float)l;
        if (l < min_l) min_l = l;
        if (l > max_l) max_l = l;
    }

    /* Optional auto-level + brightness boost */
    double denom = (max_l > min_l) ? (max_l - min_l) : 1.0;
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = lum[i];
        if (auto_level && max_l > min_l)
            v = (v - min_l) * (255.0 / denom);
        v = clamp_d(v * brightness, 0.0, 255.0);
        lum[i] = (float)v;
        sum += v;
    }

    /* High-contrast Xerox burn around image mean (matches PIL ImageEnhance.Contrast) */
    double mean = (n > 0) ? (sum / (double)n) : 127.5;
    for (size_t i = 0; i < n; i++) {
        double v = mean + ((double)lum[i] - mean) * contrast;
        lum[i] = (float)clamp_d(v, 0.0, 255.0);
    }

    /* Separable 5-tap Gaussian blur [1 4 6 4 1]/16 for unsharp mask */
    for (size_t y = 0; y < h; y++) {
        const float *row = lum + y * w;
        float *dst = tmp + y * w;
        for (size_t x = 0; x < w; x++) {
            size_t xm2 = (x >= 2) ? x - 2 : 0;
            size_t xm1 = (x >= 1) ? x - 1 : 0;
            size_t xp1 = (x + 1 < w) ? x + 1 : w - 1;
            size_t xp2 = (x + 2 < w) ? x + 2 : w - 1;
            dst[x] = (row[xm2] + 4.0f * row[xm1] + 6.0f * row[x] +
                      4.0f * row[xp1] + row[xp2]) * (1.0f / 16.0f);
        }
    }
    for (size_t y = 0; y < h; y++) {
        size_t ym2 = (y >= 2) ? y - 2 : 0;
        size_t ym1 = (y >= 1) ? y - 1 : 0;
        size_t yp1 = (y + 1 < h) ? y + 1 : h - 1;
        size_t yp2 = (y + 2 < h) ? y + 2 : h - 1;
        for (size_t x = 0; x < w; x++) {
            blur[y * w + x] = (tmp[ym2 * w + x] + 4.0f * tmp[ym1 * w + x] +
                               6.0f * tmp[y * w + x] + 4.0f * tmp[yp1 * w + x] +
                               tmp[yp2 * w + x]) * (1.0f / 16.0f);
        }
    }

    /* Unsharp mask: amount 180% (1.8), threshold 3 */
    for (size_t i = 0; i < n; i++) {
        double diff = (double)lum[i] - (double)blur[i];
        if (fabs(diff) >= 3.0) {
            lum[i] = (float)clamp_d((double)lum[i] + 1.8 * diff, 0.0, 255.0);
        }
    }

    free(tmp);
    free(blur);

    /* 1-bit Floyd-Steinberg error diffusion */
    double *err_cur = calloc(w + 2, sizeof(double));
    double *err_nxt = calloc(w + 2, sizeof(double));
    if (!err_cur || !err_nxt) die("out of memory allocating xerox dither buffer");

    for (size_t y = 0; y < h; y++) {
        memset(err_nxt, 0, (w + 2) * sizeof(double));
        for (size_t x = 0; x < w; x++) {
            size_t idx = y * w + x;
            double val = (double)lum[idx] + err_cur[x + 1];
            uint8_t bit = (val >= 127.5) ? 1u : 0u;
            double q = bit ? 255.0 : 0.0;
            double err = val - q;

            err_cur[x + 2] += err * (7.0 / 16.0);
            err_nxt[x]     += err * (3.0 / 16.0);
            err_nxt[x + 1] += err * (5.0 / 16.0);
            err_nxt[x + 2] += err * (1.0 / 16.0);

            bits[idx] = bit;
        }
        double *swp = err_cur;
        err_cur = err_nxt;
        err_nxt = swp;
    }

    free(err_cur);
    free(err_nxt);
    free(lum);
    return bits;
}

static uint8_t *expand_1bit_rgb(const uint8_t *bits, size_t n, RGB ink, RGB paper) {
    uint8_t *rgb = malloc(n * 3);
    if (!rgb) die("out of memory allocating RGB output");
    for (size_t i = 0; i < n; i++) {
        RGB c = bits[i] ? paper : ink;
        rgb[i * 3 + 0] = c.r;
        rgb[i * 3 + 1] = c.g;
        rgb[i * 3 + 2] = c.b;
    }
    return rgb;
}

static void usage(void) {
    fprintf(stderr,
        "Usage:\n"
        "  palettegen [options] <palette_image>\n"
        "  palettegen [options] -t <target_image> -o <out> <palette_image>\n"
        "  palettegen [options] -p <palette_image> -o <out> <target_image>\n"
        "  palettegen -X [options] -o <out.png> <image>\n"
        "\nPalette extraction options:\n"
        "  -m <mode>    Sampling mode: lines (default, oracle lerp lines) | stride\n"
        "  -n <N>       Number of unique colors (default: 256, range: 2..65536)\n"
        "  -L <lines>   Number of equal-length oracle lines in lines mode (default: 4)\n"
        "  -S <seed>    Deterministic PRNG seed (default: 1818)\n"
        "  -s <sort>    Sort order: lum (default), hue, sat, raw\n"
        "  -f <fmt>     Output format: ppm (default), png, jpg, hex, xc\n"
        "  -H <height>  Output LUT height in pixels (default: 1)\n"
        "  -o <file>    Output file path (default: stdout; .png/.jpg auto-select format)\n"
        "  -D <file>    Write debug PNG overlay showing the oracle lines on palette source\n"
        "\nPalette transfer & Xerox 1-bit options:\n"
        "  -t <file>    Target image to recolor using palette extracted from <palette_image>\n"
        "  -p <file>    Palette source image (positional arg then acts as <target_image>)\n"
        "  -T <mode>    Transfer mode: clut (default, luma->CLUT) | rgb (nearest RGB)\n"
        "  -d <dither>  Dithering: bayer8 (default), bayer4, fs, xerox (1-bit), none\n"
        "  -X           Shortcut for Xerox 1-bit dither (-d xerox; standalone B&W or 2-color palette)\n"
        "  -C <float>   Xerox contrast burn factor (default: 2.4)\n"
        "  -B <float>   Xerox brightness factor (default: 1.1)\n"
        "  -A           Disable auto-level stretch in clut/xerox modes\n"
        "  -P <file>    Also save extracted palette LUT to <file> (.png/.ppm) during transfer\n"
        "\nGeneral:\n"
        "  -v           Verbose telemetry to stderr\n"
        "  -h           Show this help\n");
}

int main(int argc, char **argv) {
    SampleMode mode = MODE_LINES;
    size_t k = 256;
    size_t nlines = 4;
    uint64_t seed = 1818ULL;
    size_t height = 1;
    SortMode sort_mode = SORT_LUM;
    OutFmt fmt = FMT_PPM;
    int fmt_explicit = 0;
    const char *out_path = NULL;
    const char *debug_path = NULL;
    const char *target_path = NULL;
    const char *pal_src_opt = NULL;
    const char *pal_out_path = NULL;
    TransferMode transfer_mode = TRANSFER_CLUT;
    DitherMode dither_mode = DITHER_BAYER8;
    double xerox_contrast = 2.4;
    double xerox_brightness = 1.1;
    int auto_level = 1;
    int verbose = 0;

    int opt;
    while ((opt = getopt(argc, argv, "m:n:L:S:s:f:H:o:D:t:p:T:d:XC:B:AP:vh")) != -1) {
        switch (opt) {
            case 'm':
                if (strcmp(optarg, "lines") == 0) mode = MODE_LINES;
                else if (strcmp(optarg, "stride") == 0) mode = MODE_STRIDE;
                else die("unknown -m mode (use lines or stride)");
                break;
            case 'n': {
                long v = strtol(optarg, NULL, 10);
                if (v < 2 || v > 65536) die("-n must be between 2 and 65536");
                k = (size_t)v;
                break;
            }
            case 'L': {
                long v = strtol(optarg, NULL, 10);
                if (v < 1 || v > 1024) die("-L must be between 1 and 1024");
                nlines = (size_t)v;
                break;
            }
            case 'S':
                seed = strtoull(optarg, NULL, 0);
                break;
            case 'H': {
                long v = strtol(optarg, NULL, 10);
                if (v < 1 || v > 4096) die("-H must be between 1 and 4096");
                height = (size_t)v;
                break;
            }
            case 's':
                if (strcmp(optarg, "lum") == 0) sort_mode = SORT_LUM;
                else if (strcmp(optarg, "hue") == 0) sort_mode = SORT_HUE;
                else if (strcmp(optarg, "sat") == 0) sort_mode = SORT_SAT;
                else if (strcmp(optarg, "raw") == 0) sort_mode = SORT_RAW;
                else die("unknown -s mode (use lum, hue, sat, raw)");
                break;
            case 'f':
                fmt_explicit = 1;
                if (strcmp(optarg, "ppm") == 0) fmt = FMT_PPM;
                else if (strcmp(optarg, "png") == 0) fmt = FMT_PNG;
                else if (strcmp(optarg, "jpg") == 0 || strcmp(optarg, "jpeg") == 0) fmt = FMT_JPG;
                else if (strcmp(optarg, "hex") == 0) fmt = FMT_HEX;
                else if (strcmp(optarg, "xc") == 0) fmt = FMT_XC;
                else die("unknown -f format (use ppm, png, jpg, hex, xc)");
                break;
            case 'o':
                out_path = optarg;
                break;
            case 'D':
                debug_path = optarg;
                break;
            case 't':
                target_path = optarg;
                break;
            case 'p':
                pal_src_opt = optarg;
                break;
            case 'T':
                if (strcmp(optarg, "clut") == 0) transfer_mode = TRANSFER_CLUT;
                else if (strcmp(optarg, "rgb") == 0) transfer_mode = TRANSFER_RGB;
                else die("unknown -T transfer mode (use clut or rgb)");
                break;
            case 'd':
                if (strcmp(optarg, "bayer8") == 0) dither_mode = DITHER_BAYER8;
                else if (strcmp(optarg, "bayer4") == 0) dither_mode = DITHER_BAYER4;
                else if (strcmp(optarg, "fs") == 0) dither_mode = DITHER_FS;
                else if (strcmp(optarg, "xerox") == 0) dither_mode = DITHER_XEROX;
                else if (strcmp(optarg, "none") == 0) dither_mode = DITHER_NONE;
                else die("unknown -d dither mode (use bayer8, bayer4, fs, xerox, none)");
                break;
            case 'X':
                dither_mode = DITHER_XEROX;
                break;
            case 'C':
                xerox_contrast = strtod(optarg, NULL);
                if (xerox_contrast <= 0.0 || xerox_contrast > 20.0)
                    die("-C contrast must be in (0, 20]");
                break;
            case 'B':
                xerox_brightness = strtod(optarg, NULL);
                if (xerox_brightness <= 0.0 || xerox_brightness > 10.0)
                    die("-B brightness must be in (0, 10]");
                break;
            case 'A':
                auto_level = 0;
                break;
            case 'P':
                pal_out_path = optarg;
                break;
            case 'v':
                verbose = 1;
                break;
            case 'h':
            default:
                usage();
                return (opt == 'h') ? 0 : 1;
        }
    }

    const char *pal_src_path = NULL;
    if (pal_src_opt) {
        pal_src_path = pal_src_opt;
        if (!target_path && optind < argc) target_path = argv[optind++];
    } else {
        if (optind >= argc) {
            usage();
            return 1;
        }
        pal_src_path = argv[optind++];
        if (!target_path && optind < argc) target_path = argv[optind++];
    }

    if (!fmt_explicit && out_path) {
        if (ends_with_ci(out_path, ".png")) fmt = FMT_PNG;
        else if (ends_with_ci(out_path, ".jpg") || ends_with_ci(out_path, ".jpeg")) fmt = FMT_JPG;
    }

    if ((target_path || dither_mode == DITHER_XEROX) && (fmt == FMT_HEX || fmt == FMT_XC))
        die("-f hex/xc cannot be used when rendering a dithered/transferred image");

    /* Standalone 1-bit B&W Xerox plate (single input image, no separate target) */
    if (dither_mode == DITHER_XEROX && !target_path) {
        Image src_img;
        if (load_image(pal_src_path, &src_img) < 0) return 1;

        RGB ink = {0, 0, 0};
        RGB paper = {255, 255, 255};
        uint8_t *bits = xerox_1bit_mask(&src_img, auto_level, xerox_contrast, xerox_brightness);

        if (verbose) {
            fprintf(stderr, "palettegen: xerox 1-bit %s (%zux%zu) | contrast=%.2f brightness=%.2f auto_level=%d | B&W 1-bit\n",
                    pal_src_path, src_img.w, src_img.h, xerox_contrast, xerox_brightness, auto_level);
        }

        FILE *out = stdout;
        if (out_path) {
            out = fopen(out_path, "wb");
            if (!out) {
                fprintf(stderr, "palettegen: cannot open '%s': %s\n", out_path, strerror(errno));
                free(bits);
                free(src_img.rgb);
                return 1;
            }
        }

        int xrc = 0;
        if (fmt == FMT_PNG) {
            xrc = write_png_1bit(out, bits, src_img.w, src_img.h, ink, paper);
        } else {
            uint8_t *rgb = expand_1bit_rgb(bits, src_img.w * src_img.h, ink, paper);
            if (fmt == FMT_JPG) xrc = write_jpeg_buf(out, rgb, src_img.w, src_img.h, 95);
            else xrc = write_ppm_buf(out, rgb, src_img.w, src_img.h);
            free(rgb);
        }

        if (out_path) fclose(out);
        free(bits);
        free(src_img.rgb);
        return xrc < 0 ? 1 : 0;
    }

    Image img;
    if (load_image(pal_src_path, &img) < 0) return 1;

    RGB *pal = malloc(k * sizeof(RGB));
    if (!pal) die("out of memory");

    size_t got = 0;
    Line2D *lines = NULL;

    if (mode == MODE_LINES) {
        lines = malloc(nlines * sizeof(Line2D));
        if (!lines) die("out of memory");
        double line_len = 0.0;
        got = sample_lines(&img, k, nlines, seed, pal, lines, &line_len);
        if (verbose) {
            fprintf(stderr, "palettegen: mode=lines %zux%zu | seed=%llu | L=%zu len=%.1fpx | unique=%zu/%zu\n",
                    img.w, img.h, (unsigned long long)seed, nlines, line_len, got, k);
            for (size_t l = 0; l < nlines; l++) {
                fprintf(stderr, "  line %zu: (%.1f, %.1f) -> (%.1f, %.1f)\n",
                        l + 1, lines[l].x0, lines[l].y0, lines[l].x1, lines[l].y1);
            }
        }
        if (debug_path) {
            if (write_debug_overlay(debug_path, &img, lines, nlines, k) < 0)
                fprintf(stderr, "palettegen: warning: failed to write debug overlay '%s'\n", debug_path);
        }
    } else {
        size_t step = 0, visited = 0;
        got = sample_stride(&img, k, pal, &step, &visited);
        if (verbose) {
            fprintf(stderr, "palettegen: mode=stride %zux%zu (%zu px) | step=%zu (dx=%zu/%.1f) | visited=%zu | unique=%zu/%zu\n",
                    img.w, img.h, img.w * img.h, step, step % img.w, img.w * 0.61803398875,
                    visited, got, k);
        }
    }

    if (got == 0) die("image has no pixels");

    if (got < k) {
        fprintf(stderr, "palettegen: warning: source has only %zu unique colors (< %zu), interpolating\n", got, k);
        RGB *tmp = malloc(got * sizeof(RGB));
        if (!tmp) die("out of memory");
        memcpy(tmp, pal, got * sizeof(RGB));
        if (sort_mode == SORT_LUM) qsort(tmp, got, sizeof(RGB), cmp_lum);
        for (size_t i = 0; i < k; i++) {
            if (got == 1) {
                pal[i] = tmp[0];
            } else {
                double pos = (double)i * (double)(got - 1) / (double)(k - 1);
                size_t a = (size_t)pos;
                size_t b = (a + 1 < got) ? a + 1 : a;
                double f = pos - (double)a;
                pal[i].r = (uint8_t)lround((1.0 - f) * tmp[a].r + f * tmp[b].r);
                pal[i].g = (uint8_t)lround((1.0 - f) * tmp[a].g + f * tmp[b].g);
                pal[i].b = (uint8_t)lround((1.0 - f) * tmp[a].b + f * tmp[b].b);
            }
        }
        free(tmp);
    }

    if (sort_mode == SORT_LUM) qsort(pal, k, sizeof(RGB), cmp_lum);
    else if (sort_mode == SORT_HUE) qsort(pal, k, sizeof(RGB), cmp_hue);
    else if (sort_mode == SORT_SAT) qsort(pal, k, sizeof(RGB), cmp_sat);

    /* Optionally save extracted palette alongside transfer */
    if (pal_out_path) {
        FILE *pfp = fopen(pal_out_path, "wb");
        if (!pfp) {
            fprintf(stderr, "palettegen: cannot open '%s': %s\n", pal_out_path, strerror(errno));
            free(lines);
            free(pal);
            free(img.rgb);
            return 1;
        }
        int prc = ends_with_ci(pal_out_path, ".png")
            ? write_png_pal(pfp, pal, k, height)
            : write_ppm(pfp, pal, k, height);
        fclose(pfp);
        if (prc < 0) {
            fprintf(stderr, "palettegen: failed to write palette '%s'\n", pal_out_path);
            free(lines);
            free(pal);
            free(img.rgb);
            return 1;
        }
    }

    int rc = 0;
    if (target_path) {
        Image target;
        if (load_image(target_path, &target) < 0) {
            free(lines);
            free(pal);
            free(img.rgb);
            return 1;
        }

        if (dither_mode == DITHER_XEROX) {
            RGB ink = pal[0];
            RGB paper = pal[k - 1];
            uint8_t *bits = xerox_1bit_mask(&target, auto_level, xerox_contrast, xerox_brightness);

            if (verbose) {
                fprintf(stderr, "palettegen: xerox 1-bit transfer %s -> %s (%zux%zu) | contrast=%.2f brightness=%.2f auto_level=%d | ink=#%02x%02x%02x paper=#%02x%02x%02x\n",
                        pal_src_path, target_path, target.w, target.h,
                        xerox_contrast, xerox_brightness, auto_level,
                        ink.r, ink.g, ink.b, paper.r, paper.g, paper.b);
            }

            FILE *out = stdout;
            if (out_path) {
                out = fopen(out_path, "wb");
                if (!out) {
                    fprintf(stderr, "palettegen: cannot open '%s': %s\n", out_path, strerror(errno));
                    free(bits);
                    free(target.rgb);
                    free(lines);
                    free(pal);
                    free(img.rgb);
                    return 1;
                }
            }

            if (fmt == FMT_PNG) {
                rc = write_png_1bit(out, bits, target.w, target.h, ink, paper);
            } else {
                uint8_t *rgb = expand_1bit_rgb(bits, target.w * target.h, ink, paper);
                if (fmt == FMT_JPG) rc = write_jpeg_buf(out, rgb, target.w, target.h, 95);
                else rc = write_ppm_buf(out, rgb, target.w, target.h);
                free(rgb);
            }

            if (out_path) fclose(out);
            free(bits);
            free(target.rgb);
        } else {
            uint8_t *xfer = (transfer_mode == TRANSFER_CLUT)
                ? transfer_clut(&target, pal, k, dither_mode, auto_level)
                : transfer_rgb(&target, pal, k, dither_mode);

            if (verbose) {
                const char *tstr = (transfer_mode == TRANSFER_CLUT) ? "clut" : "rgb";
                const char *dstr = (dither_mode == DITHER_BAYER8) ? "bayer8"
                                 : (dither_mode == DITHER_BAYER4) ? "bayer4"
                                 : (dither_mode == DITHER_FS)     ? "fs" : "none";
                fprintf(stderr, "palettegen: transfer %s -> %s (%zux%zu) | T=%s dither=%s auto_level=%d | colors=%zu\n",
                        pal_src_path, target_path, target.w, target.h, tstr, dstr, auto_level, k);
            }

            FILE *out = stdout;
            if (out_path) {
                out = fopen(out_path, "wb");
                if (!out) {
                    fprintf(stderr, "palettegen: cannot open '%s': %s\n", out_path, strerror(errno));
                    free(xfer);
                    free(target.rgb);
                    free(lines);
                    free(pal);
                    free(img.rgb);
                    return 1;
                }
            }

            if (fmt == FMT_PNG) rc = write_png_buf(out, xfer, target.w, target.h);
            else if (fmt == FMT_JPG) rc = write_jpeg_buf(out, xfer, target.w, target.h, 95);
            else rc = write_ppm_buf(out, xfer, target.w, target.h);

            if (out_path) fclose(out);
            free(xfer);
            free(target.rgb);
        }
    } else {
        FILE *out = stdout;
        if (out_path) {
            out = fopen(out_path, "wb");
            if (!out) {
                fprintf(stderr, "palettegen: cannot open '%s': %s\n", out_path, strerror(errno));
                free(lines);
                free(pal);
                free(img.rgb);
                return 1;
            }
        }

        switch (fmt) {
            case FMT_PPM:
                rc = write_ppm(out, pal, k, height);
                break;
            case FMT_PNG:
                rc = write_png_pal(out, pal, k, height);
                break;
            case FMT_JPG: {
                uint8_t *buf = malloc(k * height * 3);
                if (!buf) die("out of memory");
                for (size_t y = 0; y < height; y++)
                    memcpy(buf + y * k * 3, pal, k * 3);
                rc = write_jpeg_buf(out, buf, k, height, 95);
                free(buf);
                break;
            }
            case FMT_HEX:
                for (size_t i = 0; i < k; i++)
                    fprintf(out, "#%02x%02x%02x\n", pal[i].r, pal[i].g, pal[i].b);
                break;
            case FMT_XC:
                for (size_t i = 0; i < k; i++)
                    fprintf(out, "%sxc:'#%02x%02x%02x'", i ? " " : "", pal[i].r, pal[i].g, pal[i].b);
                fputc('\n', out);
                break;
        }

        if (out_path) fclose(out);
    }

    free(lines);
    free(pal);
    free(img.rgb);
    return rc < 0 ? 1 : 0;
}

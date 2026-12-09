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
    FMT_HEX,
    FMT_XC
} OutFmt;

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

static void usage(void) {
    fprintf(stderr,
        "Usage: palettegen [options] <image>\n"
        "  -m <mode>    Sampling mode: lines (default, oracle lerp lines) | stride\n"
        "  -n <N>       Number of unique colors (default: 256, range: 2..65536)\n"
        "  -L <lines>   Number of equal-length oracle lines in lines mode (default: 4)\n"
        "  -S <seed>    Deterministic PRNG seed (default: 1818)\n"
        "  -s <sort>    Sort order: lum (default), hue, sat, raw\n"
        "  -f <fmt>     Output format: ppm (default), png, hex, xc\n"
        "  -H <height>  Output LUT height in pixels (default: 1)\n"
        "  -o <file>    Output file path (default: stdout; .png auto-selects PNG)\n"
        "  -D <file>    Write debug PNG overlay showing the oracle lines on source\n"
        "  -v           Verbose sampling telemetry to stderr\n"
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
    int verbose = 0;

    int opt;
    while ((opt = getopt(argc, argv, "m:n:L:S:s:f:H:o:D:vh")) != -1) {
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
                else if (strcmp(optarg, "hex") == 0) fmt = FMT_HEX;
                else if (strcmp(optarg, "xc") == 0) fmt = FMT_XC;
                else die("unknown -f format (use ppm, png, hex, xc)");
                break;
            case 'o':
                out_path = optarg;
                break;
            case 'D':
                debug_path = optarg;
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

    if (optind >= argc) {
        usage();
        return 1;
    }

    if (!fmt_explicit && out_path && ends_with_ci(out_path, ".png"))
        fmt = FMT_PNG;

    Image img;
    if (load_image(argv[optind], &img) < 0) return 1;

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

    int rc = 0;
    switch (fmt) {
        case FMT_PPM:
            rc = write_ppm(out, pal, k, height);
            break;
        case FMT_PNG:
            rc = write_png_pal(out, pal, k, height);
            break;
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
    free(lines);
    free(pal);
    free(img.rgb);
    return rc < 0 ? 1 : 0;
}

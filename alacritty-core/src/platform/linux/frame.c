// The native frame of Linux (alacritty-core/src/frame.h). It draws the screen with pango and cairo into a memfd that the frame
// creates with MFD_ALLOW_SEALING, sizes to width x 4 x height bytes and seals with F_SEAL_SHRINK and F_SEAL_GROW, so the
// host maps and copies it (core docs/spec/native-surfaces.md#image-frames-on-linux). Its pixels are the CAIRO_FORMAT_ARGB32
// of cairo, which a little-endian machine stores as premultiplied B, G, R, A, the bgra8 format of the image envelope.
// fontconfig finds the fonts, pango shapes each cell and chooses the fallback font of a character that the terminal font
// lacks, and gdk-pixbuf decodes the inline images. Every rectangle that the draw computes is in the coordinates of the
// macOS frame, with the origin at the bottom left, so both frames report the same render metadata
// (alacritty-core/src/frame.rs); fill_rect converts a rectangle to the top-left coordinates of cairo.
//
// A Linux host copies each frame and has no lease mode, so the frame has one target, the memfd, and no frame_hold or
// frame_release. A strip frame keeps the strip store and the composition of the macOS frame (platform/darwin/frame.m):
// strips keyed by the serialized cells of a row, a draw of the rows that no strip holds, and a composition that copies only
// the row bands whose strips differ from those that the memfd holds from the last composition.

#define _GNU_SOURCE
#include "frame.h"

#include <cairo.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// The font owns its pango description and the family name that fontconfig matched.
struct FrameFont {
    PangoFontDescription *description;
    char *family;
};

// The serialized cells of a row: the key of a strip.
typedef struct {
    uint8_t *bytes;
    size_t length;
    bool present;
} RowCells;

struct Frame {
    // The sealed memfd and its shared mapping, which the draw writes and the host copies.
    int descriptor;
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    // A strip frame keeps a strip store: slots of one row strip each, cell height pixel rows of the frame width, two for
    // each row that the frame shows. A slot holds the strip of one row content, keyed by the serialized cells of that row
    // (with a hash of each to skip unequal rows), so a row that moves on the screen reuses the strip of its cells. Each slot
    // records the pixel rows that a draw filled (the frame cuts its last row when the rows do not fit) and the draw that
    // last used it; a slot that no row of the current draw uses is dropped, the oldest first, when a row needs a new one.
    // row_slots names the slot of each screen row of the last draw. The margin below the rows holds the default background
    // at its own position, from margin_top to the frame height.
    uint8_t strip;
    uint8_t *store;
    size_t slot_bytes;
    uint32_t slot_count;
    uint32_t slot_height;
    uint64_t *slot_hashes;
    uint32_t *slot_filled;
    uint64_t *slot_used;
    RowCells *slot_cells;
    uint32_t *row_slots;
    uint32_t row_count;
    uint8_t *margin;
    uint32_t margin_top;
    uint8_t margin_filled;
    // The epoch of the store, which changes whenever the store is made or emptied, and the version of each slot, which
    // changes whenever a draw fills the slot, so the memfd knows whether the strip of a band is still the one it holds.
    uint64_t store_epoch;
    uint64_t *slot_versions;
    uint64_t slot_fills;
    uint64_t draws;
    // The overlay of a strip frame: pixels of the frame size into which the draw composites the inline images over a copy
    // of the strip pixels under them.
    uint8_t *overlay;
    // The configuration that the slots were drawn with and the count of strips that the last draw drew.
    uint8_t *configuration;
    size_t configuration_length;
    uint32_t strips_drawn;
    // The step times of the last draw.
    FrameSteps steps;
    // Whether row_slots holds the strip of each row of the last draw, which ended without an error, so a row that did not
    // change since keeps its strip.
    uint8_t rows_valid;
    // What the last composition left in the memfd: the store epoch that it composed from (0 when the pixels are unknown),
    // the slot and slot version of each row band, whether it holds the margin, and the rectangles that it applied over the
    // strips.
    uint64_t target_epoch;
    uint32_t band_count;
    uint32_t *band_slots;
    uint64_t *band_versions;
    uint8_t margin_held;
    uint8_t *target_rects;
    size_t target_rects_length;
    // The objects that every draw of the frame uses, made at the first draw and again when what they are made from changes:
    // the cairo surface over the memfd and its context, the row surface and its context, the pango context and layout, and
    // the font description at the family and size of the metrics with the underline metrics of that font. paint_creations
    // counts them.
    cairo_surface_t *surface;
    cairo_t *cr;
    PangoContext *context;
    PangoLayout *layout;
    // The row surface: one row of the frame width and the cell height, with its context, into which the draw draws the
    // cells of each row before it copies the pixel rows inside the frame into the memfd.
    cairo_surface_t *row_surface;
    cairo_t *row_cr;
    uint32_t row_height;
    PangoFontDescription *description;
    char *description_family;
    double description_size;
    double underline_position;
    double underline_thickness;
    uint32_t paint_creations;
};

static uint64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

// A growable byte buffer for the serialized rows, the configuration and the rectangles of a composition.
typedef struct {
    uint8_t *bytes;
    size_t length;
    size_t capacity;
    bool failed;
} Buffer;

static void buffer_append(Buffer *buffer, const void *bytes, size_t length) {
    if (buffer->failed) return;
    if (buffer->length + length > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 64;
        while (capacity < buffer->length + length) capacity *= 2;
        uint8_t *grown = realloc(buffer->bytes, capacity);
        if (!grown) {
            buffer->failed = true;
            return;
        }
        buffer->bytes = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->bytes + buffer->length, bytes, length);
    buffer->length += length;
}

static void buffer_free(Buffer *buffer) {
    free(buffer->bytes);
    buffer->bytes = NULL;
    buffer->length = buffer->capacity = 0;
}

// A rectangle of rows y and columns x in the coordinates of the frame with the origin at the bottom left.
typedef struct {
    double x;
    double y;
    double width;
    double height;
} Rect;

static Rect rect_make(double x, double y, double width, double height) {
    Rect rect = {x, y, width, height};
    return rect;
}

static void set_rgb(cairo_t *cr, const uint8_t rgb[3]) {
    cairo_set_source_rgb(cr, rgb[0] / 255.0, rgb[1] / 255.0, rgb[2] / 255.0);
}

static void fill_rect(cairo_t *cr, const Frame *frame, Rect rect) {
    cairo_rectangle(cr, rect.x, (double)frame->height - rect.y - rect.height, rect.width, rect.height);
    cairo_fill(cr);
}

// Creates the memfd of a frame of the given size, sealed against shrinking and growing, and maps it. Returns false on
// failure, with nothing left open.
static bool frame_target_create(Frame *frame) {
    size_t size = (size_t)frame->width * 4 * frame->height;
    int descriptor = memfd_create("soksak-alacritty-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (descriptor < 0) return false;
    if (ftruncate(descriptor, (off_t)size) != 0 || fcntl(descriptor, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0) {
        close(descriptor);
        return false;
    }
    void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    if (pixels == MAP_FAILED) {
        close(descriptor);
        return false;
    }
    frame->descriptor = descriptor;
    frame->pixels = pixels;
    return true;
}

static Frame *frame_create(uint32_t width_px, uint32_t height_px) {
    // A cairo image surface holds at most 32767 pixels in each direction, the limit that the host also checks.
    if (width_px == 0 || height_px == 0 || width_px > 32767 || height_px > 32767) return NULL;
    Frame *frame = calloc(1, sizeof(Frame));
    if (!frame) return NULL;
    frame->descriptor = -1;
    frame->width = width_px;
    frame->height = height_px;
    if (!frame_target_create(frame)) {
        free(frame);
        return NULL;
    }
    return frame;
}

Frame *frame_new(uint32_t width_px, uint32_t height_px) {
    return frame_create(width_px, height_px);
}

// Creates a frame that keeps a strip store keyed by row content and composes each draw on the CPU. The first draw sizes the
// store.
Frame *frame_new_strip(uint32_t width_px, uint32_t height_px) {
    Frame *frame = frame_create(width_px, height_px);
    if (!frame) return NULL;
    frame->strip = 1;
    frame->overlay = calloc(1, (size_t)width_px * 4 * height_px);
    if (!frame->overlay) {
        frame_drop(frame);
        return NULL;
    }
    return frame;
}

int frame_descriptor(Frame *frame) {
    return frame ? frame->descriptor : -1;
}

// Decodes the first image of the data with gdk-pixbuf into a cairo image surface, or returns NULL when the data is
// missing or does not decode.
static cairo_surface_t *image_decode(const uint8_t *data, size_t length) {
    if (!data || length == 0) return NULL;
    GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
    if (!loader) return NULL;
    bool written = gdk_pixbuf_loader_write(loader, data, length, NULL);
    bool closed = gdk_pixbuf_loader_close(loader, NULL);
    GdkPixbuf *pixbuf = written && closed ? gdk_pixbuf_loader_get_pixbuf(loader) : NULL;
    if (!pixbuf || gdk_pixbuf_get_colorspace(pixbuf) != GDK_COLORSPACE_RGB || gdk_pixbuf_get_bits_per_sample(pixbuf) != 8) {
        g_object_unref(loader);
        return NULL;
    }
    int width = gdk_pixbuf_get_width(pixbuf);
    int height = gdk_pixbuf_get_height(pixbuf);
    int channels = gdk_pixbuf_get_n_channels(pixbuf);
    bool alpha = gdk_pixbuf_get_has_alpha(pixbuf);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        g_object_unref(loader);
        return NULL;
    }
    cairo_surface_flush(surface);
    const uint8_t *source = gdk_pixbuf_read_pixels(pixbuf);
    int source_stride = gdk_pixbuf_get_rowstride(pixbuf);
    uint8_t *target = cairo_image_surface_get_data(surface);
    int target_stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < height; y++) {
        const uint8_t *from = source + (size_t)y * source_stride;
        uint32_t *to = (uint32_t *)(target + (size_t)y * target_stride);
        for (int x = 0; x < width; x++) {
            const uint8_t *pixel = from + (size_t)x * channels;
            uint32_t a = alpha ? pixel[3] : 255;
            uint32_t r = (pixel[0] * a + 127) / 255;
            uint32_t g = (pixel[1] * a + 127) / 255;
            uint32_t b = (pixel[2] * a + 127) / 255;
            to[x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    cairo_surface_mark_dirty(surface);
    g_object_unref(loader);
    return surface;
}

// The size at which a frame draws an image. False when the image has no area at that size.
static bool inline_image_drawn_size(cairo_surface_t *image, uint32_t requested_width, uint32_t requested_height,
                                    uint8_t preserve_aspect_ratio, double *drawn_width, double *drawn_height) {
    double natural_width = cairo_image_surface_get_width(image);
    double natural_height = cairo_image_surface_get_height(image);
    double width = requested_width ? requested_width : natural_width;
    double height = requested_height ? requested_height : natural_height;
    if (preserve_aspect_ratio) {
        if (requested_width && !requested_height) {
            height = width * natural_height / natural_width;
        } else if (!requested_width && requested_height) {
            width = height * natural_width / natural_height;
        }
    }
    *drawn_width = width;
    *drawn_height = height;
    return width > 0 && height > 0;
}

int frame_inline_image_drawn_height(const uint8_t *data, size_t length, uint32_t width, uint32_t height,
                                    uint8_t preserve_aspect_ratio, uint32_t *drawn_height) {
    cairo_surface_t *image = image_decode(data, length);
    if (!image) return 0;
    double size[2] = {0, 0};
    bool drawable = inline_image_drawn_size(image, width, height, preserve_aspect_ratio, &size[0], &size[1]);
    cairo_surface_destroy(image);
    if (!drawable) return 0;
    *drawn_height = (uint32_t)ceil(size[1]);
    return 1;
}

// An image whose origin is past the frame has no pixel to draw. Both draws skip it.
static bool inline_image_outside(const Frame *frame, const InlineImageRaster *raster) {
    return raster->x >= frame->width || (int64_t)raster->y >= (int64_t)frame->height;
}

// Decodes an inline image and gives the size at which the frame draws it, or returns NULL when the data is missing or
// does not decode. Both draws use it, so they refuse and size the same images.
static cairo_surface_t *inline_image_decode(const InlineImageRaster *raster, double *drawn_width, double *drawn_height) {
    cairo_surface_t *image = image_decode(raster->data, raster->data_len);
    if (!image) return NULL;
    if (!inline_image_drawn_size(image, raster->width, raster->height, raster->preserve_aspect_ratio, drawn_width,
                                 drawn_height)) {
        cairo_surface_destroy(image);
        return NULL;
    }
    return image;
}

// Paints an image scaled to its drawn size with its top left at (x, y) of the top-left coordinates of cairo.
static void image_paint(cairo_t *cr, cairo_surface_t *image, double x, double y, double width, double height) {
    cairo_save(cr);
    cairo_rectangle(cr, x, y, width, height);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, width / cairo_image_surface_get_width(image), height / cairo_image_surface_get_height(image));
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}

// A pango context for a cairo context, with the font options and the transformation of that context. The metrics and the
// draw create their contexts the same way, so they measure the same glyphs.
static PangoContext *context_create(cairo_t *cr) {
    PangoContext *context = pango_cairo_create_context(cr);
    if (!context) return NULL;
    pango_context_set_round_glyph_positions(context, FALSE);
    // The metrics of the font are its design metrics at the size, as CoreText gives them: hinted metrics round the ascent
    // and the descent each to whole pixels, so a font twice as large would not make a cell twice as high.
    cairo_font_options_t *options = cairo_font_options_create();
    cairo_font_options_set_hint_metrics(options, CAIRO_HINT_METRICS_OFF);
    pango_cairo_context_set_font_options(context, options);
    cairo_font_options_destroy(options);
    return context;
}

// The description of a font at a size in device pixels.
static PangoFontDescription *description_at(const FrameFont *font, double size) {
    PangoFontDescription *description = pango_font_description_copy(font->description);
    pango_font_description_set_absolute_size(description, size * PANGO_SCALE);
    return description;
}

int frame_draw(Frame *frame, Screen *screen, Metrics *metrics) {
    return frame_draw_with_inline_images(frame, screen, metrics, NULL, 0, NULL);
}

// Drops the cairo contexts, the pango context and the layout, so the next draw makes them again with the initial state.
static void frame_paint_abort(Frame *frame) {
    if (frame->layout) g_object_unref(frame->layout);
    if (frame->context) g_object_unref(frame->context);
    if (frame->cr) cairo_destroy(frame->cr);
    if (frame->row_cr) cairo_destroy(frame->row_cr);
    frame->layout = NULL;
    frame->context = NULL;
    frame->cr = NULL;
    frame->row_cr = NULL;
}

// Makes the cairo surface over the memfd, its context, the pango context and the layout when the frame has none. Returns
// -1 when one cannot be made.
static int frame_paint_context(Frame *frame) {
    if (!frame->surface) {
        cairo_surface_t *surface = cairo_image_surface_create_for_data(
            frame->pixels, CAIRO_FORMAT_ARGB32, (int)frame->width, (int)frame->height, (int)((size_t)frame->width * 4));
        if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(surface);
            return -1;
        }
        frame->surface = surface;
        frame->paint_creations++;
    }
    if (!frame->cr) {
        cairo_t *cr = cairo_create(frame->surface);
        if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
            cairo_destroy(cr);
            return -1;
        }
        frame->cr = cr;
        frame->paint_creations++;
    }
    if (!frame->context) {
        frame->context = context_create(frame->cr);
        if (!frame->context) return -1;
        frame->paint_creations++;
    }
    if (!frame->layout) {
        frame->layout = pango_layout_new(frame->context);
        if (!frame->layout) return -1;
        frame->paint_creations++;
        // frame_paint_font sets a description only when it makes one, so a new layout takes the kept one here.
        if (frame->description) pango_layout_set_font_description(frame->layout, frame->description);
    }
    return 0;
}

// Makes the row surface of the cell height of the metrics and its context when the frame has none or the cell height
// changed. Returns -1 when one cannot be made.
static int frame_paint_row(Frame *frame, Metrics *metrics) {
    if (metrics->cell_height == 0) return -1;
    if (frame->row_surface && frame->row_height != metrics->cell_height) {
        if (frame->row_cr) cairo_destroy(frame->row_cr);
        cairo_surface_destroy(frame->row_surface);
        frame->row_cr = NULL;
        frame->row_surface = NULL;
    }
    if (!frame->row_surface) {
        cairo_surface_t *surface =
            cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)frame->width, (int)metrics->cell_height);
        if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(surface);
            return -1;
        }
        frame->row_surface = surface;
        frame->row_height = metrics->cell_height;
        frame->paint_creations++;
    }
    if (!frame->row_cr) {
        cairo_t *cr = cairo_create(frame->row_surface);
        if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
            cairo_destroy(cr);
            return -1;
        }
        frame->row_cr = cr;
        frame->paint_creations++;
    }
    return 0;
}

// Copies the pixel rows of the row surface that lie inside the frame to the place of the row in the memfd.
static void frame_copy_row(Frame *frame, uint32_t row) {
    cairo_surface_flush(frame->row_surface);
    const uint8_t *source = cairo_image_surface_get_data(frame->row_surface);
    size_t stride = (size_t)cairo_image_surface_get_stride(frame->row_surface);
    size_t bytes_per_row = (size_t)frame->width * 4;
    uint64_t top = (uint64_t)row * frame->row_height;
    for (uint32_t y = 0; y < frame->row_height && top + y < frame->height; y++) {
        memcpy(frame->pixels + (size_t)(top + y) * bytes_per_row, source + y * stride, bytes_per_row);
    }
}

// Makes the description of the font of the metrics at their size, with its underline metrics, when the family or the size
// differs from the kept description, and sets it on the layout. Returns -1 when it cannot be made.
static int frame_paint_font(Frame *frame, Metrics *metrics) {
    if (!metrics->font) return -1;
    if (frame->description && frame->description_size == metrics->font_size &&
        strcmp(frame->description_family, metrics->font->family) == 0) {
        return 0;
    }
    if (frame->description) pango_font_description_free(frame->description);
    free(frame->description_family);
    frame->description = NULL;
    frame->description_family = strdup(metrics->font->family);
    if (!frame->description_family) return -1;
    frame->description = description_at(metrics->font, metrics->font_size);
    frame->paint_creations++;
    frame->description_size = metrics->font_size;
    pango_layout_set_font_description(frame->layout, frame->description);
    PangoFontMetrics *font_metrics = pango_context_get_metrics(frame->context, frame->description, NULL);
    if (!font_metrics) return -1;
    // pango states the position of the top of the underline above the baseline; the macOS frame and the render metadata
    // state its middle, as CoreText does.
    frame->underline_thickness = pango_font_metrics_get_underline_thickness(font_metrics) / (double)PANGO_SCALE;
    frame->underline_position =
        pango_font_metrics_get_underline_position(font_metrics) / (double)PANGO_SCALE - frame->underline_thickness / 2;
    pango_font_metrics_unref(font_metrics);
    return 0;
}

#ifdef SOKSAK_DIAGNOSTICS
static void store_cell_bounds(RenderCell *cell, Rect bounds) {
    if (!cell || bounds.width <= 0 || bounds.height <= 0) return;
    cell->has_ink = 1;
    cell->ink_x = bounds.x;
    cell->ink_y = bounds.y;
    cell->ink_width = bounds.width;
    cell->ink_height = bounds.height;
}
#endif

// Draws the screen with pango and cairo into the memfd. Without a row selection it draws the whole frame: the background,
// every cell, the inline images and the cursor. With a selection (one flag per screen row) it draws only the selected
// rows, each from a fill of its row box with the default background, as the strips of a strip frame, and the margin below
// the rows; the frame then composes the images and the cursor itself. The draw leaves the state of the cairo contexts as
// it found them.
//
// The cells of each row are drawn into the row surface, which is the row box, and the pixel rows inside the frame are
// copied into the memfd, so ink that extends above or below its row stays in that row and a row has the same pixels
// wherever it lies. cairo does not draw a glyph that the edge of its surface cuts with the pixels of the same glyph inside
// the surface: the top pixel row of a digit that the frame cut at its bottom lost its antialiased ink. A row cut by the
// frame is therefore drawn whole into the row surface, as the strip that a strip frame shows in its place was drawn. The
// cells come in the order of their rows; a cell of an earlier row after a later one fails the draw.
static int frame_draw_cairo(Frame *frame, Screen *screen, Metrics *metrics, InlineImageRaster *images,
                            uint32_t image_count, RenderOutput *render_output, const uint8_t *rows) {
#ifdef SOKSAK_DIAGNOSTICS
    if (render_output && (!render_output->cells || render_output->cell_capacity < screen->cell_count)) return -1;
#else
    (void)render_output;
#endif
    if (!metrics->font) return -1;
    if (frame_paint_context(frame) != 0 || frame_paint_row(frame, metrics) != 0 || frame_paint_font(frame, metrics) != 0) {
        frame_paint_abort(frame);
        return -1;
    }
    cairo_t *frame_cr = frame->cr;
    cairo_t *cr = frame->row_cr;
    PangoLayout *layout = frame->layout;
    size_t bytes_per_row = (size_t)frame->width * 4;
    // The composition and the strip store write the memfd outside cairo.
    cairo_surface_mark_dirty(frame->surface);
    cairo_save(frame_cr);
    double descent = metrics->descent;
    double underline_thickness = frame->underline_thickness;
    double underline_position = frame->underline_position;
#ifdef SOKSAK_DIAGNOSTICS
    if (render_output) {
        render_output->cell_count = screen->cell_count;
        render_output->bytes_per_row = bytes_per_row;
        render_output->ascent = metrics->ascent;
        render_output->descent = descent;
        render_output->leading = metrics->leading;
        render_output->underline_position = underline_position;
        render_output->underline_thickness = underline_thickness;
    }
#else
    (void)bytes_per_row;
#endif

    set_rgb(frame_cr, screen->default_background);
    if (!rows) {
        fill_rect(frame_cr, frame, rect_make(0, 0, frame->width, frame->height));
    } else {
        for (uint32_t row = 0; row < screen->height; row++) {
            if (!rows[row]) continue;
            fill_rect(frame_cr, frame,
                      rect_make(0, (double)frame->height - ((double)row + 1.0) * metrics->cell_height, frame->width,
                                metrics->cell_height));
        }
        // The margin below the rows holds the default background, so the strips cover the whole frame.
        double rows_height = (double)screen->height * metrics->cell_height;
        if (rows_height < (double)frame->height) {
            fill_rect(frame_cr, frame, rect_make(0, 0, frame->width, (double)frame->height - rows_height));
        }
    }
    cairo_surface_flush(frame->surface);

    // The row whose cells the row surface holds, translated so that the coordinates of the frame address it.
    int64_t drawn_row = -1;
    for (uint32_t i = 0; i < screen->cell_count; i++) {
        Cell *cell = &screen->cells[i];
        if ((int64_t)cell->row < drawn_row) {
            cairo_restore(cr);
            cairo_restore(frame_cr);
            return -1;
        }
        if (rows && (cell->row >= screen->height || !rows[cell->row])) continue;
        double x = cell->col * (double)metrics->cell_width;
        double y = (double)frame->height - ((double)cell->row + 1.0) * metrics->cell_height;
        if ((int64_t)cell->row != drawn_row) {
            if (drawn_row >= 0) {
                cairo_restore(cr);
                frame_copy_row(frame, (uint32_t)drawn_row);
            }
            cairo_save(cr);
            cairo_translate(cr, 0, -((double)cell->row * metrics->cell_height));
            set_rgb(cr, screen->default_background);
            fill_rect(cr, frame, rect_make(0, y, frame->width, metrics->cell_height));
            drawn_row = cell->row;
        }
#ifdef SOKSAK_DIAGNOSTICS
        RenderCell *render_cell = NULL;
        if (render_output) {
            render_cell = &render_output->cells[i];
            memset(render_cell, 0, sizeof(*render_cell));
            render_cell->row = cell->row;
            render_cell->col = cell->col;
            render_cell->width = cell->width;
        }
#endif
        const uint8_t *foreground = cell->has_fg ? cell->fg : screen->default_foreground;
        const uint8_t *background = cell->has_bg ? cell->bg : screen->default_background;
        bool background_drawn = cell->has_bg;
        if (cell->inverse) {
            const uint8_t *swapped = background;
            background = foreground;
            foreground = swapped;
            // The macOS frame fills a cell whose color is not the default background object; an inverse cell always
            // has another color object.
            background_drawn = true;
        }
#ifdef SOKSAK_DIAGNOSTICS
        if (render_cell) {
            memcpy(render_cell->foreground, foreground, sizeof(render_cell->foreground));
            memcpy(render_cell->background, background, sizeof(render_cell->background));
        }
#endif
        // The default background was filled already.
        if (background_drawn) {
            set_rgb(cr, background);
            fill_rect(cr, frame, rect_make(x, y, metrics->cell_width * (double)cell->width, metrics->cell_height));
        }

        if (cell->ch_len > 0 && cell->width > 0) {
            if (!cell->ch) {
                frame_paint_abort(frame);
                return -1;
            }
            // A space draws no ink, so it needs no layout.
            bool space = cell->ch_len == 1 && cell->ch[0] == ' ';
            if (!space) {
                pango_layout_set_text(layout, (const char *)cell->ch, (int)cell->ch_len);
                PangoLayoutLine *line = pango_layout_get_line_readonly(layout, 0);
                if (!line) {
                    frame_paint_abort(frame);
                    return -1;
                }
#ifdef SOKSAK_DIAGNOSTICS
                if (render_cell) render_cell->font_run_count = g_slist_length(line->runs);
#endif
                PangoRectangle ink;
                PangoRectangle logical;
                pango_layout_get_extents(layout, &ink, &logical);
                // A wide character narrower than two cells (a fallback font of Hangul, for example) is centred in its
                // two cells without changing its size; a character wider than two cells starts at its cell.
                double offset = 0;
                if (cell->width == 2) {
                    double advance = logical.width / (double)PANGO_SCALE;
                    double span = metrics->cell_width * 2.0;
                    if (advance < span) offset = (span - advance) / 2;
                }
                // The baseline is descent above the bottom of the row, in the top-left coordinates of cairo.
                double baseline = (double)frame->height - (y + descent);
                double layout_top = baseline - pango_layout_get_baseline(layout) / (double)PANGO_SCALE;
#ifdef SOKSAK_DIAGNOSTICS
                if (render_cell) {
                    double ink_left = x + offset + ink.x / (double)PANGO_SCALE;
                    double ink_top = layout_top + ink.y / (double)PANGO_SCALE;
                    double ink_height = ink.height / (double)PANGO_SCALE;
                    store_cell_bounds(render_cell, rect_make(ink_left, (double)frame->height - ink_top - ink_height,
                                                             ink.width / (double)PANGO_SCALE, ink_height));
                }
#else
                (void)ink;
#endif
                set_rgb(cr, foreground);
                cairo_move_to(cr, x + offset, layout_top);
                pango_cairo_show_layout(cr, layout);
            }
        }

        // The underline spans the whole cell at the underline position and thickness of the font, no thinner than one
        // pixel.
        if (cell->underline && cell->width > 0) {
            double thickness = underline_thickness > 1.0 ? underline_thickness : 1.0;
            double top = y + descent + underline_position - thickness / 2;
            Rect underline = rect_make(x, top > y ? top : y, metrics->cell_width * (double)cell->width, thickness);
#ifdef SOKSAK_DIAGNOSTICS
            if (render_cell) {
                render_cell->has_underline = 1;
                render_cell->underline_x = underline.x;
                render_cell->underline_y = underline.y;
                render_cell->underline_width = underline.width;
                render_cell->underline_height = underline.height;
            }
#endif
            set_rgb(cr, foreground);
            fill_rect(cr, frame, underline);
        }
    }
    if (drawn_row >= 0) {
        cairo_restore(cr);
        frame_copy_row(frame, (uint32_t)drawn_row);
    }
    if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
        frame_paint_abort(frame);
        return -1;
    }
    // The rows were copied into the memfd outside cairo.
    cairo_surface_mark_dirty(frame->surface);
    cr = frame_cr;

    for (uint32_t i = 0; !rows && i < image_count; i++) {
        InlineImageRaster *raster = &images[i];
        if (!raster->visible || inline_image_outside(frame, raster)) continue;
        double width = 0;
        double height = 0;
        cairo_surface_t *image = inline_image_decode(raster, &width, &height);
        if (!image) {
            frame_paint_abort(frame);
            return -1;
        }
        image_paint(cr, image, raster->x, raster->y, width, height);
        cairo_surface_destroy(image);
    }

    // The cursor draws the one state that the service computed for this frame: the draw makes no timer or animation, and
    // a cursor outside the screen is not drawn.
    if (!rows && screen->cursor_visible && screen->cursor_blink_visible && screen->cursor_shape != 4 &&
        screen->cursor_col < screen->width && screen->cursor_row < screen->height) {
        double cursor_x = screen->cursor_col * (double)metrics->cell_width;
        double cursor_y = (double)frame->height - ((double)screen->cursor_row + 1.0) * metrics->cell_height;
        double cursor_width = metrics->cell_width * (double)screen->cursor_width;
        double cursor_height = metrics->cell_height;
#ifdef SOKSAK_DIAGNOSTICS
        if (render_output) {
            render_output->cursor_visible = 1;
            render_output->cursor_x = cursor_x;
            render_output->cursor_y = cursor_y;
            render_output->cursor_width = cursor_width;
            render_output->cursor_height = cursor_height;
            render_output->cursor_border = 0;
            render_output->cursor_blend_difference = screen->cursor_shape == 0;
            memcpy(render_output->cursor_color, screen->default_cursor, sizeof(render_output->cursor_color));
            if (screen->cursor_shape == 1) {
                render_output->cursor_height = 2.0;
            } else if (screen->cursor_shape == 2) {
                render_output->cursor_width = 2.0;
            } else if (screen->cursor_shape == 3) {
                render_output->cursor_border = 2.0;
            }
        }
#endif
        set_rgb(cr, screen->default_cursor);
        if (screen->cursor_shape == 1) {
            // The underline lies at the bottom of the cell.
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y, cursor_width, 2.0));
        } else if (screen->cursor_shape == 2) {
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y, 2.0, cursor_height));
        } else if (screen->cursor_shape == 0) {
            // A block fills its cells whatever the focus; the service already chose the unfocused shape (solid is a
            // block). The difference with white inverts the pixels under it.
            cairo_save(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_DIFFERENCE);
            cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y, cursor_width, cursor_height));
            cairo_restore(cr);
        } else {
            double edge = 2.0;
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y, cursor_width, edge));
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y + cursor_height - edge, cursor_width, edge));
            fill_rect(cr, frame, rect_make(cursor_x, cursor_y + edge, edge, cursor_height - 2.0 * edge));
            fill_rect(cr, frame, rect_make(cursor_x + cursor_width - edge, cursor_y + edge, edge, cursor_height - 2.0 * edge));
        }
    }
#ifdef SOKSAK_DIAGNOSTICS
    else if (render_output) {
        render_output->cursor_visible = 0;
        render_output->cursor_blend_difference = 0;
        render_output->cursor_x = render_output->cursor_y = 0;
        render_output->cursor_width = render_output->cursor_height = 0;
        render_output->cursor_border = 0;
    }
#endif

    cairo_restore(cr);
    cairo_surface_flush(frame->surface);
    if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
        // A context in an error state stays in it, so the next draw makes a new one.
        frame_paint_abort(frame);
        return -1;
    }
    return 0;
}

#define NO_SLOT UINT32_MAX

// The pixels of pixel row y of the strips: the row of the slot of its screen row, or the margin below the rows.
static const uint8_t *strip_row_pixels(const Frame *frame, uint32_t y) {
    size_t pixel_row = (size_t)frame->width * 4;
    if (y >= frame->margin_top) return frame->margin + (size_t)(y - frame->margin_top) * pixel_row;
    uint32_t slot = frame->row_slots[y / frame->slot_height];
    return frame->store + slot * frame->slot_bytes + (size_t)(y % frame->slot_height) * pixel_row;
}

// A hash of the serialized cells of a row, which skips the slots of other rows; equal bytes decide a match.
static uint64_t row_hash(const Buffer *cells) {
    const uint8_t *bytes = cells->bytes;
    size_t length = cells->length;
    uint64_t hash = 0x9E3779B97F4A7C15ULL ^ length;
    size_t i = 0;
    for (; i + 8 <= length; i += 8) {
        uint64_t word;
        memcpy(&word, bytes + i, 8);
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDULL;
        hash ^= hash >> 32;
    }
    uint64_t tail = 0;
    if (length > i) memcpy(&tail, bytes + i, length - i);
    hash = (hash ^ tail) * 0xFF51AFD7ED558CCDULL;
    return hash ^ (hash >> 32);
}

static void slot_cells_forget(RowCells *cells) {
    free(cells->bytes);
    cells->bytes = NULL;
    cells->length = 0;
    cells->present = false;
}

static void strip_store_free(Frame *frame) {
    for (uint32_t slot = 0; frame->slot_cells && slot < frame->slot_count; slot++) slot_cells_forget(&frame->slot_cells[slot]);
    free(frame->store);
    free(frame->slot_hashes);
    free(frame->slot_filled);
    free(frame->slot_used);
    free(frame->slot_versions);
    free(frame->slot_cells);
    free(frame->row_slots);
    free(frame->margin);
    frame->store = NULL;
    frame->slot_hashes = NULL;
    frame->slot_filled = NULL;
    frame->slot_used = NULL;
    frame->slot_versions = NULL;
    frame->slot_cells = NULL;
    frame->row_slots = NULL;
    frame->margin = NULL;
    frame->slot_count = 0;
    frame->row_count = 0;
    frame->margin_filled = 0;
}

// Drops every strip, so the next draw draws every row and the margin.
static void strip_store_clear(Frame *frame) {
    for (uint32_t slot = 0; slot < frame->slot_count; slot++) {
        slot_cells_forget(&frame->slot_cells[slot]);
        frame->slot_filled[slot] = 0;
        frame->slot_used[slot] = 0;
    }
    frame->margin_filled = 0;
    frame->rows_valid = 0;
    frame->store_epoch++;
}

// Sizes an empty store for a configuration: two slots for each screen row that the frame shows, a slot of the cell height,
// and the margin from the end of the rows to the frame height. Returns -1 when an allocation fails.
static int strip_store_reset(Frame *frame, Screen *screen, Metrics *metrics) {
    strip_store_free(frame);
    frame->rows_valid = 0;
    frame->store_epoch++;
    if (metrics->cell_height == 0) return -1;
    uint64_t rows_height = (uint64_t)screen->height * metrics->cell_height;
    uint64_t fitting = ((uint64_t)frame->height + metrics->cell_height - 1) / metrics->cell_height;
    uint32_t shown = (uint32_t)((uint64_t)screen->height < fitting ? (uint64_t)screen->height : fitting);
    size_t pixel_row = (size_t)frame->width * 4;
    frame->slot_height = metrics->cell_height;
    frame->slot_bytes = pixel_row * metrics->cell_height;
    frame->slot_count = 2 * shown;
    frame->margin_top = (uint32_t)(rows_height < (uint64_t)frame->height ? rows_height : (uint64_t)frame->height);
    frame->row_count = screen->height;
    size_t slots = frame->slot_count ? frame->slot_count : 1;
    size_t margin_bytes = (size_t)(frame->height - frame->margin_top) * pixel_row;
    frame->store = malloc(slots * frame->slot_bytes);
    frame->slot_hashes = calloc(slots, sizeof(uint64_t));
    frame->slot_filled = calloc(slots, sizeof(uint32_t));
    frame->slot_used = calloc(slots, sizeof(uint64_t));
    frame->slot_versions = calloc(slots, sizeof(uint64_t));
    frame->slot_cells = calloc(slots, sizeof(RowCells));
    frame->row_slots = calloc(screen->height ? screen->height : 1, sizeof(uint32_t));
    frame->margin = malloc(margin_bytes ? margin_bytes : 1);
    if (!frame->store || !frame->slot_hashes || !frame->slot_filled || !frame->slot_used || !frame->slot_versions ||
        !frame->slot_cells || !frame->row_slots || !frame->margin) {
        strip_store_free(frame);
        return -1;
    }
    return 0;
}

// The slot that holds the strip of the cells, or NO_SLOT.
static uint32_t strip_store_find(Frame *frame, uint64_t hash, const Buffer *row_cells) {
    for (uint32_t slot = 0; slot < frame->slot_count; slot++) {
        if (frame->slot_hashes[slot] != hash) continue;
        const RowCells *held = &frame->slot_cells[slot];
        if (held->present && held->length == row_cells->length &&
            (held->length == 0 || memcmp(held->bytes, row_cells->bytes, held->length) == 0)) {
            return slot;
        }
    }
    return NO_SLOT;
}

// A slot for the strip of new cells: an empty slot, otherwise the slot that the oldest draw used among the slots that the
// current draw does not use. The rows of a draw use at most half of the slots, so a slot is always found.
static uint32_t strip_store_take(Frame *frame) {
    uint32_t oldest = NO_SLOT;
    for (uint32_t slot = 0; slot < frame->slot_count; slot++) {
        if (!frame->slot_cells[slot].present) return slot;
        if (frame->slot_used[slot] == frame->draws) continue;
        if (oldest == NO_SLOT || frame->slot_used[slot] < frame->slot_used[oldest]) oldest = slot;
    }
    return oldest;
}

// A rectangle of pixels that a composition changes over the strips, in the order of the array: the overlay under an
// image, the color of a fill, or one minus the pixel for a difference fill, as the difference with white gives.
typedef enum { COMPOSE_OVERLAY, COMPOSE_FILL, COMPOSE_DIFFERENCE } ComposeKind;

typedef struct {
    uint32_t left;
    uint32_t top;
    uint32_t right;
    uint32_t bottom;
    uint8_t bgr[3];
    ComposeKind kind;
} ComposeRect;

// Appends a rectangle given in the bottom-left coordinates of the draw. It covers the pixels whose centres it contains, on
// its left and top edges but not on its right and bottom edges, and is clamped to the frame.
static void compose_append(Buffer *rects, const Frame *frame, Rect rect, const uint8_t rgb[3], ComposeKind kind) {
    double top = (double)frame->height - rect.y - rect.height;
    ComposeRect item = {
        .left = (uint32_t)fmax(ceil(rect.x - 0.5), 0.0),
        .top = (uint32_t)fmax(ceil(top - 0.5), 0.0),
        .right = (uint32_t)fmin(fmax(ceil(rect.x + rect.width - 0.5), 0.0), (double)frame->width),
        .bottom = (uint32_t)fmin(fmax(ceil(top + rect.height - 0.5), 0.0), (double)frame->height),
        .bgr = {rgb[2], rgb[1], rgb[0]},
        .kind = kind,
    };
    buffer_append(rects, &item, sizeof(item));
}

// Composites the visible inline images into the overlay: it copies the strip pixels of every image rectangle into the
// overlay first, so a later image that overlaps an earlier one keeps the earlier image under it, then paints every image in
// order as the full draw paints it, and appends the rectangle of each image, limited to the frame, to rects. An image that
// does not decode returns -1.
static int frame_draw_overlay(Frame *frame, InlineImageRaster *images, uint32_t image_count, Buffer *rects) {
    size_t bytes_per_row = (size_t)frame->width * 4;
    cairo_surface_t **decoded = calloc(image_count, sizeof(cairo_surface_t *));
    double (*sizes)[2] = calloc(image_count, sizeof(double[2]));
    if (!decoded || !sizes) {
        free(decoded);
        free(sizes);
        return -1;
    }
    int result = 0;
    size_t first_rect = rects->length / sizeof(ComposeRect);
    for (uint32_t i = 0; i < image_count; i++) {
        InlineImageRaster *raster = &images[i];
        if (!raster->visible || inline_image_outside(frame, raster)) continue;
        cairo_surface_t *image = inline_image_decode(raster, &sizes[i][0], &sizes[i][1]);
        if (!image) {
            result = -1;
            break;
        }
        // Above the frame: no row of the image is on the frame.
        if (raster->y + ceil(sizes[i][1]) <= 0) {
            cairo_surface_destroy(image);
            continue;
        }
        decoded[i] = image;
        ComposeRect item = {
            .left = raster->x,
            .top = (uint32_t)(raster->y > 0 ? raster->y : 0),
            .right = (uint32_t)fmin((double)frame->width, raster->x + ceil(sizes[i][0])),
            .bottom = (uint32_t)fmin((double)frame->height, (double)raster->y + ceil(sizes[i][1])),
            .kind = COMPOSE_OVERLAY,
        };
        for (uint32_t y = item.top; y < item.bottom; y++) {
            memcpy(frame->overlay + y * bytes_per_row + item.left * 4, strip_row_pixels(frame, y) + item.left * 4,
                   (size_t)(item.right - item.left) * 4);
        }
        buffer_append(rects, &item, sizeof(item));
    }
    if (result == 0 && rects->length / sizeof(ComposeRect) > first_rect) {
        cairo_surface_t *surface = cairo_image_surface_create_for_data(frame->overlay, CAIRO_FORMAT_ARGB32,
                                                                       (int)frame->width, (int)frame->height,
                                                                       (int)bytes_per_row);
        cairo_t *cr = cairo_create(surface);
        for (uint32_t i = 0; i < image_count; i++) {
            if (decoded[i]) image_paint(cr, decoded[i], images[i].x, images[i].y, sizes[i][0], sizes[i][1]);
        }
        result = cairo_status(cr) == CAIRO_STATUS_SUCCESS ? 0 : -1;
        cairo_destroy(cr);
        cairo_surface_flush(surface);
        cairo_surface_destroy(surface);
    }
    for (uint32_t i = 0; i < image_count; i++) {
        if (decoded[i]) cairo_surface_destroy(decoded[i]);
    }
    free(decoded);
    free(sizes);
    return rects->failed ? -1 : result;
}

// Whether two lists of rectangles name the same rectangles field by field; the padding of a ComposeRect is not compared.
static bool compose_rects_equal(const uint8_t *left, size_t left_length, const Buffer *right) {
    bool equal = left && left_length == right->length;
    const ComposeRect *a = (const ComposeRect *)left;
    const ComposeRect *b = (const ComposeRect *)right->bytes;
    for (size_t i = 0; equal && i < left_length / sizeof(ComposeRect); i++) {
        equal = a[i].left == b[i].left && a[i].top == b[i].top && a[i].right == b[i].right && a[i].bottom == b[i].bottom &&
                a[i].kind == b[i].kind && memcmp(a[i].bgr, b[i].bgr, 3) == 0;
    }
    return equal;
}

// Marks the row bands, and the margin, that the rectangles cover.
static void compose_mark(const Frame *frame, const uint8_t *rects, size_t length, uint8_t *bands, uint32_t band_count,
                         uint8_t *margin) {
    const ComposeRect *items = (const ComposeRect *)rects;
    for (size_t i = 0; i < length / sizeof(ComposeRect); i++) {
        if (items[i].top >= items[i].bottom) continue;
        uint32_t last = (items[i].bottom - 1) / frame->slot_height;
        for (uint32_t band = items[i].top / frame->slot_height; band <= last && band < band_count; band++) bands[band] = 1;
        if (items[i].bottom > frame->margin_top) *margin = 1;
    }
}

// Copies into the memfd the strip of each row band whose strip differs from the one that the memfd holds from the last
// composition, every band under the rectangles of that composition and of this one, and the margin when the memfd does
// not hold it; then applies the rectangles. Returns -1 when memory runs out, and leaves the pixels of the memfd unknown.
static int frame_compose(Frame *frame, const Buffer *rects) {
    uint32_t band_count = frame->slot_height ? (frame->margin_top + frame->slot_height - 1) / frame->slot_height : 0;
    bool known = frame->target_epoch == frame->store_epoch && frame->band_count == band_count;
    frame->target_epoch = 0;
    if (!known) {
        free(frame->band_slots);
        free(frame->band_versions);
        frame->band_slots = calloc(band_count ? band_count : 1, sizeof(uint32_t));
        frame->band_versions = calloc(band_count ? band_count : 1, sizeof(uint64_t));
        frame->band_count = band_count;
    }
    uint8_t *needed = calloc(band_count ? band_count : 1, 1);
    uint8_t *kept_rects = malloc(rects->length ? rects->length : 1);
    if (!frame->band_slots || !frame->band_versions || !needed || !kept_rects) {
        free(needed);
        free(kept_rects);
        return -1;
    }
    uint8_t margin = !known || !frame->margin_held;
    for (uint32_t band = 0; band < band_count; band++) {
        uint32_t slot = frame->row_slots[band];
        needed[band] = !known || frame->band_slots[band] != slot || frame->band_versions[band] != frame->slot_versions[slot];
    }
    // A band under the same fills as in the last composition already holds them, so equal rectangles without inline images
    // mark no band; an inline image may change its pixels at the same place.
    const uint8_t *previous = known ? frame->target_rects : NULL;
    bool images = false;
    for (size_t i = 0; i < rects->length / sizeof(ComposeRect); i++) {
        images = images || ((const ComposeRect *)rects->bytes)[i].kind == COMPOSE_OVERLAY;
    }
    if (images || !compose_rects_equal(previous, frame->target_rects_length, rects)) {
        if (previous) compose_mark(frame, previous, frame->target_rects_length, needed, band_count, &margin);
        compose_mark(frame, rects->bytes, rects->length, needed, band_count, &margin);
    }

    size_t bytes_per_row = (size_t)frame->width * 4;
    uint32_t composed = 0;
    for (uint32_t band = 0; band < band_count; band++) {
        if (!needed[band]) continue;
        composed++;
        uint32_t end = (band + 1) * frame->slot_height;
        uint32_t bottom = end < frame->margin_top ? end : frame->margin_top;
        for (uint32_t y = band * frame->slot_height; y < bottom; y++) {
            memcpy(frame->pixels + y * bytes_per_row, strip_row_pixels(frame, y), bytes_per_row);
        }
    }
    for (uint32_t y = frame->margin_top; margin && y < frame->height; y++) {
        memcpy(frame->pixels + y * bytes_per_row, strip_row_pixels(frame, y), bytes_per_row);
    }
    frame->steps.composed = composed;
    // A rectangle is applied over the pixel rows that this composition copied; a row that it did not copy holds the same
    // rectangles from the last composition, and a difference fill applied twice would undo itself.
    const ComposeRect *items = (const ComposeRect *)rects->bytes;
    for (size_t i = 0; i < rects->length / sizeof(ComposeRect); i++) {
        const ComposeRect *rect = &items[i];
        for (uint32_t y = rect->top; y < rect->bottom; y++) {
            if (y < frame->margin_top ? !needed[y / frame->slot_height] : !margin) continue;
            uint8_t *row = frame->pixels + y * bytes_per_row;
            if (rect->kind == COMPOSE_OVERLAY) {
                memcpy(row + rect->left * 4, frame->overlay + y * bytes_per_row + rect->left * 4,
                       (size_t)(rect->right - rect->left) * 4);
                continue;
            }
            for (uint32_t x = rect->left; x < rect->right; x++) {
                uint8_t *pixel = row + x * 4;
                for (int channel = 0; channel < 3; channel++) {
                    pixel[channel] = rect->kind == COMPOSE_FILL ? rect->bgr[channel] : 255 - pixel[channel];
                }
                pixel[3] = 255;
            }
        }
    }
    free(needed);
    for (uint32_t band = 0; band < band_count; band++) {
        frame->band_slots[band] = frame->row_slots[band];
        frame->band_versions[band] = frame->slot_versions[frame->row_slots[band]];
    }
    frame->margin_held = 1;
    if (rects->length) memcpy(kept_rects, rects->bytes, rects->length);
    free(frame->target_rects);
    frame->target_rects = kept_rects;
    frame->target_rects_length = rects->length;
    frame->target_epoch = frame->store_epoch;
    return 0;
}

// Copies the pixel rows of each row that the draw drew from the memfd into its slot, and the margin when the store has
// none.
static void strip_store_fill(Frame *frame, const uint8_t *rows, uint32_t row_count) {
    size_t pixel_row = (size_t)frame->width * 4;
    for (uint32_t row = 0; row < row_count; row++) {
        if (!rows[row]) continue;
        uint32_t slot = frame->row_slots[row];
        uint32_t top = row * frame->slot_height;
        for (uint32_t y = 0; y < frame->slot_filled[slot]; y++) {
            memcpy(frame->store + slot * frame->slot_bytes + y * pixel_row, frame->pixels + (size_t)(top + y) * pixel_row,
                   pixel_row);
        }
    }
    if (!frame->margin_filled) {
        for (uint32_t y = frame->margin_top; y < frame->height; y++) {
            memcpy(frame->margin + (size_t)(y - frame->margin_top) * pixel_row, frame->pixels + (size_t)y * pixel_row,
                   pixel_row);
        }
        frame->margin_filled = 1;
    }
}

static void row_buffers_free(Buffer *cells, uint32_t count) {
    for (uint32_t row = 0; row < count; row++) buffer_free(&cells[row]);
    free(cells);
}

// Draws the screen from strips. Each row that the frame shows takes the slot that holds the strip of its cells; the cell
// loop of the full draw draws the rows whose cells no slot holds into the memfd, and their pixels fill new slots.
// frame_compose copies the strip of each row and the margin below the rows into the memfd, copies the inline images that
// frame_draw_overlay composited, and draws the cursor with the fills of the full draw. It collects no render metadata
// (-3).
static int frame_draw_strips(Frame *frame, Screen *screen, Metrics *metrics, InlineImageRaster *images, uint32_t image_count,
                             RenderOutput *render_output) {
    if (render_output) return -3;
    uint64_t started = monotonic_ns();
    // A change of the frame, the font or the default colors empties the store, so every row is drawn again.
    Buffer configuration = {0};
    buffer_append(&configuration, &frame->width, sizeof(frame->width));
    buffer_append(&configuration, &frame->height, sizeof(frame->height));
    buffer_append(&configuration, &screen->width, sizeof(screen->width));
    buffer_append(&configuration, &screen->height, sizeof(screen->height));
    buffer_append(&configuration, &metrics->cell_width, sizeof(metrics->cell_width));
    buffer_append(&configuration, &metrics->cell_height, sizeof(metrics->cell_height));
    buffer_append(&configuration, &metrics->font_size, sizeof(metrics->font_size));
    buffer_append(&configuration, &metrics->font, sizeof(metrics->font));
    buffer_append(&configuration, screen->default_foreground, 3);
    buffer_append(&configuration, screen->default_background, 3);
    if (configuration.failed) {
        buffer_free(&configuration);
        return -1;
    }
    if (!frame->configuration || frame->configuration_length != configuration.length ||
        memcmp(frame->configuration, configuration.bytes, configuration.length) != 0) {
        free(frame->configuration);
        frame->configuration = NULL;
        frame->configuration_length = 0;
        if (strip_store_reset(frame, screen, metrics) != 0) {
            buffer_free(&configuration);
            return -1;
        }
        frame->configuration = configuration.bytes;
        frame->configuration_length = configuration.length;
    } else {
        buffer_free(&configuration);
    }
    // A row that did not change since the last draw keeps its strip, and its cells are not serialized. The last draw has
    // the configuration of this one, because a change of the configuration emptied the store and row_slots.
    const uint8_t *changed = frame->rows_valid ? screen->rows_changed : NULL;
    frame->rows_valid = 0;
    uint32_t row_total = screen->height;
    Buffer *cells = calloc(row_total ? row_total : 1, sizeof(Buffer));
    uint8_t *rows = calloc(row_total ? row_total : 1, 1);
    if (!cells || !rows) {
        free(cells);
        free(rows);
        return -1;
    }
    uint32_t serialized_rows = 0;
    for (uint32_t row = 0; row < row_total; row++) {
        if (!(changed && !changed[row])) serialized_rows++;
    }
    for (uint32_t i = 0; i < screen->cell_count; i++) {
        Cell *cell = &screen->cells[i];
        if (cell->row >= row_total) {
            row_buffers_free(cells, row_total);
            free(rows);
            return -1;
        }
        if (changed && !changed[cell->row]) continue;
        Buffer *data = &cells[cell->row];
        buffer_append(data, &cell->col, sizeof(cell->col));
        buffer_append(data, &cell->width, sizeof(cell->width));
        buffer_append(data, &cell->ch_len, sizeof(cell->ch_len));
        if (cell->ch_len > 0 && cell->ch) buffer_append(data, cell->ch, cell->ch_len);
        buffer_append(data, cell->fg, 3);
        buffer_append(data, cell->bg, 3);
        uint8_t flags[4] = {cell->has_fg, cell->has_bg, cell->inverse, cell->underline};
        buffer_append(data, flags, sizeof(flags));
    }
    for (uint32_t row = 0; row < row_total; row++) {
        if (cells[row].failed) {
            row_buffers_free(cells, row_total);
            free(rows);
            return -1;
        }
    }
    frame->steps.serialized = serialized_rows;
    frame->draws++;
    uint64_t serialized = monotonic_ns();
    frame->steps.cells_ns = serialized - started;
    uint32_t count = 0;
    // The kept rows mark their slots first, so a changed row never takes a slot that a kept row shows.
    for (uint32_t row = 0; changed && row < row_total; row++) {
        if (!changed[row] && frame->row_slots[row] != NO_SLOT) frame->slot_used[frame->row_slots[row]] = frame->draws;
    }
    for (uint32_t row = 0; row < row_total; row++) {
        if (changed && !changed[row]) continue;
        // The pixel rows of this row inside the frame; a row below the frame has none and takes no slot.
        uint64_t top = (uint64_t)row * frame->slot_height;
        uint32_t shown = 0;
        if (top < frame->height) {
            uint64_t left = frame->height - top;
            shown = (uint32_t)(left < frame->slot_height ? left : frame->slot_height);
        }
        frame->row_slots[row] = NO_SLOT;
        if (shown == 0) continue;
        uint64_t hash = row_hash(&cells[row]);
        uint32_t slot = strip_store_find(frame, hash, &cells[row]);
        frame->row_slots[row] = slot;
        // A strip drawn at the last row, which the frame cuts, holds fewer pixel rows than a row above needs.
        if (slot != NO_SLOT && frame->slot_filled[slot] >= shown) {
            frame->slot_used[slot] = frame->draws;
            continue;
        }
        if (slot == NO_SLOT) {
            slot = strip_store_take(frame);
            if (slot == NO_SLOT) {
                // The slots that this draw took hold no pixels yet.
                strip_store_clear(frame);
                row_buffers_free(cells, row_total);
                free(rows);
                return -1;
            }
            // The slot takes the serialized cells of the row as its key.
            RowCells *held = &frame->slot_cells[slot];
            slot_cells_forget(held);
            held->bytes = cells[row].bytes;
            held->length = cells[row].length;
            held->present = true;
            cells[row].bytes = NULL;
            cells[row].length = cells[row].capacity = 0;
            frame->slot_hashes[slot] = hash;
            frame->row_slots[row] = slot;
        }
        frame->slot_filled[slot] = shown;
        frame->slot_used[slot] = frame->draws;
        frame->slot_versions[slot] = ++frame->slot_fills;
        rows[row] = 1;
        count++;
    }
    row_buffers_free(cells, row_total);
    uint64_t matched = monotonic_ns();
    frame->steps.match_ns = matched - serialized;
    if (count > 0 || !frame->margin_filled) {
        int result = frame_draw_cairo(frame, screen, metrics, NULL, 0, NULL, rows);
        if (result != 0) {
            // A slot that the draw did not fill holds unknown pixels, and the draw wrote the memfd, so the next draw draws
            // every row and composes every band.
            strip_store_clear(frame);
            free(rows);
            return result;
        }
        strip_store_fill(frame, rows, row_total);
    }
    free(rows);
    frame->strips_drawn = count;
    frame->steps.rows = count;
    uint64_t drawn = monotonic_ns();
    frame->steps.paint_ns = drawn - matched;

    // The inline images are composited by the draw over a copy of the strip pixels under them, so their pixels equal the
    // full frame; frame_compose copies these rectangles over the strips.
    Buffer rects = {0};
    if (image_count > 0) {
        int result = frame_draw_overlay(frame, images, image_count, &rects);
        if (result != 0) {
            buffer_free(&rects);
            return result;
        }
    }
    if (screen->cursor_visible && screen->cursor_blink_visible && screen->cursor_shape != 4 &&
        screen->cursor_col < screen->width && screen->cursor_row < screen->height) {
        double cursor_x = screen->cursor_col * (double)metrics->cell_width;
        double cursor_y = (double)frame->height - ((double)screen->cursor_row + 1.0) * metrics->cell_height;
        double cursor_width = metrics->cell_width * (double)screen->cursor_width;
        double cursor_height = metrics->cell_height;
        const uint8_t *color = screen->default_cursor;
        if (screen->cursor_shape == 1) {
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y, cursor_width, 2.0), color, COMPOSE_FILL);
        } else if (screen->cursor_shape == 2) {
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y, 2.0, cursor_height), color, COMPOSE_FILL);
        } else if (screen->cursor_shape == 0) {
            const uint8_t white[3] = {255, 255, 255};
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y, cursor_width, cursor_height), white,
                           COMPOSE_DIFFERENCE);
        } else {
            double edge = 2.0;
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y, cursor_width, edge), color, COMPOSE_FILL);
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y + cursor_height - edge, cursor_width, edge), color,
                           COMPOSE_FILL);
            compose_append(&rects, frame, rect_make(cursor_x, cursor_y + edge, edge, cursor_height - 2.0 * edge), color,
                           COMPOSE_FILL);
            compose_append(&rects, frame,
                           rect_make(cursor_x + cursor_width - edge, cursor_y + edge, edge, cursor_height - 2.0 * edge),
                           color, COMPOSE_FILL);
        }
    }
    if (rects.failed) {
        buffer_free(&rects);
        return -1;
    }
    int composed = frame_compose(frame, &rects);
    buffer_free(&rects);
    if (composed != 0) return composed;
    frame->rows_valid = 1;
    frame->steps.compose_ns = monotonic_ns() - drawn;
    return 0;
}

#ifdef SOKSAK_DIAGNOSTICS
uint32_t frame_strips_drawn(Frame *frame) {
    return frame->strips_drawn;
}

uint32_t frame_paint_creations(Frame *frame) {
    return frame->paint_creations;
}
#endif

int frame_draw_with_inline_images(Frame *frame, Screen *screen, Metrics *metrics, InlineImageRaster *images,
                                  uint32_t image_count, RenderOutput *render_output) {
    if (!frame || !screen || !metrics) return -1;
    frame->steps = (FrameSteps){0};
    // The one target of the frame is the memfd: identifier 0, never held or in use.
    frame->steps.targets = 1;
    if (frame->strip) return frame_draw_strips(frame, screen, metrics, images, image_count, render_output);
    uint64_t started = monotonic_ns();
    int result = frame_draw_cairo(frame, screen, metrics, images, image_count, render_output, NULL);
    frame->steps.paint_ns = monotonic_ns() - started;
    frame->steps.rows = screen->height;
    return result;
}

void frame_steps(Frame *frame, FrameSteps *out) {
    *out = frame->steps;
}

void frame_drop(Frame *frame) {
    if (!frame) return;
    frame_paint_abort(frame);
    if (frame->surface) cairo_surface_destroy(frame->surface);
    if (frame->row_surface) cairo_surface_destroy(frame->row_surface);
    if (frame->description) pango_font_description_free(frame->description);
    free(frame->description_family);
    if (frame->pixels) munmap(frame->pixels, (size_t)frame->width * 4 * frame->height);
    if (frame->descriptor >= 0) close(frame->descriptor);
    strip_store_free(frame);
    free(frame->overlay);
    free(frame->configuration);
    free(frame->band_slots);
    free(frame->band_versions);
    free(frame->target_rects);
    free(frame);
}

// Matches a pattern with fontconfig and returns the family of the matched font, or NULL. When wanted is not NULL, the
// match counts only when one of the family names of the matched font equals it, because fontconfig answers every pattern
// with some font.
static char *matched_family(FcPattern *pattern, const char *wanted) {
    if (!FcConfigSubstitute(NULL, pattern, FcMatchPattern)) return NULL;
    FcDefaultSubstitute(pattern);
    FcResult result = FcResultNoMatch;
    FcPattern *match = FcFontMatch(NULL, pattern, &result);
    if (!match) return NULL;
    char *family = NULL;
    FcChar8 *name = NULL;
    for (int index = 0; FcPatternGetString(match, FC_FAMILY, index, &name) == FcResultMatch; index++) {
        if (!wanted || strcmp((const char *)name, wanted) == 0) {
            family = strdup(wanted ? wanted : (const char *)name);
            break;
        }
    }
    FcPatternDestroy(match);
    return family;
}

static FrameFont *font_with_family(char *family) {
    if (!family) return NULL;
    FrameFont *font = malloc(sizeof(FrameFont));
    PangoFontDescription *description = font ? pango_font_description_new() : NULL;
    if (!description) {
        free(font);
        free(family);
        return NULL;
    }
    pango_font_description_set_family(description, family);
    font->description = description;
    font->family = family;
    return font;
}

FrameFont *frame_font_system_monospace(void) {
    // The family monospace is the fixed-pitch font that the fontconfig configuration of the user names.
    FcPattern *pattern = FcNameParse((const FcChar8 *)"monospace");
    if (!pattern) return NULL;
    char *family = matched_family(pattern, NULL);
    FcPatternDestroy(pattern);
    return font_with_family(family);
}

FrameFont *frame_font_named(const char *family) {
    if (!family || family[0] == '\0') return NULL;
    FcPattern *pattern = FcPatternCreate();
    if (!pattern) return NULL;
    if (!FcPatternAddString(pattern, FC_FAMILY, (const FcChar8 *)family)) {
        FcPatternDestroy(pattern);
        return NULL;
    }
    char *matched = matched_family(pattern, family);
    FcPatternDestroy(pattern);
    return font_with_family(matched);
}

char *frame_font_family(const FrameFont *font) {
    if (!font) return NULL;
    return strdup(font->family);
}

void frame_font_drop(FrameFont *font) {
    if (!font) return;
    pango_font_description_free(font->description);
    free(font->family);
    free(font);
}

Metrics frame_metrics(const FrameFont *frame_font, double font_size, double scale) {
    Metrics metrics = {0};
    if (!frame_font) return metrics;
    double scaled_font_size = font_size * scale;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surface);
    PangoContext *context = cairo_status(cr) == CAIRO_STATUS_SUCCESS ? context_create(cr) : NULL;
    PangoLayout *layout = context ? pango_layout_new(context) : NULL;
    if (layout) {
        PangoFontDescription *description = description_at(frame_font, scaled_font_size);
        pango_layout_set_font_description(layout, description);
        // The cell width is the advance of 'M'.
        pango_layout_set_text(layout, "M", 1);
        PangoRectangle logical;
        pango_layout_get_extents(layout, NULL, &logical);
        PangoFontMetrics *font_metrics = pango_context_get_metrics(context, description, NULL);
        double ascent = pango_font_metrics_get_ascent(font_metrics) / (double)PANGO_SCALE;
        double descent = pango_font_metrics_get_descent(font_metrics) / (double)PANGO_SCALE;
        // The height of a line is ascent, descent and the line gap of the font; the leading is that gap.
        double height = pango_font_metrics_get_height(font_metrics) / (double)PANGO_SCALE;
        double leading = height > ascent + descent ? height - ascent - descent : 0;
        pango_font_metrics_unref(font_metrics);
        pango_font_description_free(description);
        metrics.cell_width = (uint32_t)ceil(logical.width / (double)PANGO_SCALE);
        metrics.ascent = ascent;
        metrics.descent = descent;
        metrics.leading = leading;
        metrics.cell_height = (uint32_t)ceil(ascent + descent + leading);
        metrics.font_size = scaled_font_size;
        metrics.font = frame_font;
        g_object_unref(layout);
    }
    if (context) g_object_unref(context);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    return metrics;
}

int frame_pixel(Frame *frame, uint32_t x, uint32_t y, uint8_t *out) {
    if (!frame || !frame->pixels || !out) return -1;
    if (x >= frame->width || y >= frame->height) return -1;
    const uint8_t *pixel = frame->pixels + (size_t)y * frame->width * 4 + (size_t)x * 4;
    memcpy(out, pixel, 4);
    return 0;
}

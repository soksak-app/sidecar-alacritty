#ifndef SOKSAK_FRAME_H
#define SOKSAK_FRAME_H

// The native frame interface. platform/darwin/frame.m implements it with CoreText and IOSurface,
// platform/linux/frame.c with pango, cairo and a sealed memfd, and platform/windows/frame.c with GDI, Uniscribe and a
// section backed by the paging file (docs/spec/alacritty-core.md#windows-platform); alacritty-core/src/frame.rs calls it.

#include <stdint.h>
#include <stddef.h>
#include <string.h>

// The terminal font, made from an installed family name or from the system fixed-pitch font.
struct FrameFont;
typedef struct FrameFont FrameFont;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t cell_width;
    uint32_t cell_height;
    double font_size;
    const FrameFont *font; // the font that measures the cells and draws the characters
    double ascent;
    double descent;
    double leading;
} Metrics;

typedef struct {
    uint32_t col;
    uint32_t row;
    uint32_t width;
    const uint8_t *ch;
    uint32_t ch_len;
    uint8_t fg[3];
    uint8_t bg[3];
    uint8_t has_fg;
    uint8_t has_bg;
    uint8_t inverse;
    uint8_t underline;
} Cell;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t cursor_col;
    uint32_t cursor_row;
    Cell *cells;
    uint32_t cell_count;
    uint8_t cursor_visible;
    uint8_t cursor_blink_visible;
    uint8_t cursor_shape; // 0 block, 1 underline, 2 beam, 3 hollow block, 4 hidden
    uint8_t default_foreground[3];
    uint8_t default_background[3];
    uint8_t default_cursor[3];
    uint32_t cursor_width; // the columns of the character at the cursor: 2 for a wide character
    // One byte for each row, nonzero for a row whose cells differ from that row of the previous draw of the frame, or NULL
    // when every row may differ. A strip frame keeps the strip of each other row without serializing its cells.
    const uint8_t *rows_changed;
} Screen;

typedef struct {
    uint32_t row;
    uint32_t col;
    uint32_t width;
    uint32_t font_run_count;
    uint8_t foreground[3];
    uint8_t background[3];
    uint8_t has_ink;
    uint8_t has_underline;
    double ink_x;
    double ink_y;
    double ink_width;
    double ink_height;
    double underline_x;
    double underline_y;
    double underline_width;
    double underline_height;
} RenderCell;

typedef struct {
    RenderCell *cells;
    uint32_t cell_capacity;
    uint32_t cell_count;
    size_t bytes_per_row;
    double ascent;
    double descent;
    double leading;
    double underline_position;
    double underline_thickness;
    uint8_t cursor_visible;
    uint8_t cursor_blend_difference;
    uint8_t cursor_color[3];
    double cursor_x;
    double cursor_y;
    double cursor_width;
    double cursor_height;
    double cursor_border;
} RenderOutput;

typedef struct {
    const uint8_t *data;
    uint32_t data_len;
    uint32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint8_t preserve_aspect_ratio;
    uint8_t visible;
} InlineImageRaster;

// The opaque frame, which the implementation of each platform defines.
struct Frame;
typedef struct Frame Frame;

// Creates a frame of the given pixel size. Returns NULL on failure.
Frame* frame_new(uint32_t width_px, uint32_t height_px);

// Creates a frame of the given pixel size that keeps the strips of rows keyed by row content and draws only the rows whose
// content no strip holds. Returns NULL on failure.
Frame* frame_new_strip(uint32_t width_px, uint32_t height_px);

#ifdef __APPLE__
// A frame keeps a pool of target surfaces. frame_hold marks the target with the surface id as held by the host, and
// frame_release returns it; a draw writes only a target that is neither held nor in use, and creates one otherwise.
// Both return -1 for an id that the frame does not have, and frame_release also for a target that is not held. Linux and
// Windows have no lease mode, so their frame has one target and neither function.
int frame_hold(Frame *frame, uint32_t id);
int frame_release(Frame *frame, uint32_t id);
#endif
// The times of the steps of the last draw, in nanoseconds: the serialization of the configuration and of the cells of each
// row (cells_ns), the lookup of the strip of each row (match_ns), the native draw of the rows that no strip holds and
// the copy of their pixels into the store (paint_ns), and the composition of the strips, the inline images and the cursor
// into the target (compose_ns); rows is the count of rows that the draw drew. A frame without strips draws every cell in
// paint_ns, and its other steps are 0.
typedef struct {
    uint64_t cells_ns;
    uint64_t match_ns;
    uint64_t paint_ns;
    uint64_t compose_ns;
    uint32_t rows;
    // The count of rows whose cells the draw serialized to look up their strips.
    uint32_t serialized;
    // The pool at the selection of the target of the draw: the identifier of the selected target, the count of targets
    // after the selection, and of the targets before the selection the count that the host held and the count of the others
    // that were in use. The one target of a Linux or Windows frame has the identifier 0 and is never held or in use.
    uint32_t target;
    uint32_t targets;
    uint32_t targets_held;
    uint32_t targets_in_use;
    // The count of rows whose strips the composition copied into the target.
    uint32_t composed;
} FrameSteps;
void frame_steps(Frame *frame, FrameSteps *out);
#ifdef SOKSAK_DIAGNOSTICS
// The count of strips that the last draw of a strip frame drew.
uint32_t frame_strips_drawn(Frame *frame);
// The count of the objects that the draws of the frame created: on macOS the bitmap contexts, fonts, color spaces and
// default colors of CoreGraphics, and on Linux the cairo surfaces and contexts, the pango contexts and layouts and the font
// descriptions.
uint32_t frame_paint_creations(Frame *frame);
#endif

#ifdef __APPLE__
// The global identifier of the IOSurface that the last draw drew into.
uint32_t frame_id(Frame *frame);

// Copies the 16-byte nonce of that IOSurface into buf, which holds at least 16 bytes.
void frame_nonce(Frame *frame, uint8_t *buf);
#endif

#ifdef __linux__
// The descriptor of the sealed memfd that the frame draws into (core docs/spec/native-surfaces.md#image-frames-on-linux).
// The frame owns it; a caller that sends it sends a duplicate.
int frame_descriptor(Frame *frame);
#endif

#ifdef _WIN32
// The handle of the section backed by the paging file that the frame draws into (core
// docs/spec/native-surfaces.md#image-frames-on-windows). The frame owns it, and the host duplicates it from this process.
void *frame_section(Frame *frame);
#endif

// Draws the screen into the frame. The cells come in the order of their rows. Returns 0 on success, -1 on failure, and
// -3 when a strip frame is asked for render metadata.
int frame_draw(Frame *frame, Screen *screen, Metrics *metrics);
int frame_draw_with_inline_images(Frame *frame, Screen *screen, Metrics *metrics,
                                  InlineImageRaster *images, uint32_t image_count,
                                  RenderOutput *render_output);
// Gives in drawn_height the height at which a frame draws the image. Returns 1, or 0 when the data does not decode or the
// image has no area at that size.
int frame_inline_image_drawn_height(const uint8_t *data, size_t length, uint32_t width, uint32_t height,
                                    uint8_t preserve_aspect_ratio, uint32_t *drawn_height);

// Releases the frame and its surfaces.
void frame_drop(Frame *frame);

// Creates the system fixed-pitch font of the user. Returns NULL when it cannot be created.
FrameFont *frame_font_system_monospace(void);
// Creates the installed font whose family name equals family. Returns NULL when there is none.
FrameFont *frame_font_named(const char *family);
void frame_font_drop(FrameFont *font);
// Returns the family name of the font as a UTF-8 string from malloc, which the caller frees.
char *frame_font_family(const FrameFont *font);

// Measures the cells of the font at font_size points and the scale. The cell width is the advance of 'M'.
Metrics frame_metrics(const FrameFont *font, double font_size, double scale);

// Reads the BGRA value of the pixel at (x, y) into out, which holds at least 4 bytes. Returns 0 on success, -1 on failure.
int frame_pixel(Frame *frame, uint32_t x, uint32_t y, uint8_t *out);

#endif // SOKSAK_FRAME_H

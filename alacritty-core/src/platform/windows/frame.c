// The native frame of Windows (alacritty-core/src/frame.h). It draws the screen with GDI into a section backed by the
// paging file that the frame creates with CreateFileMappingW, without a name, of width x 4 x height bytes rounded up to
// the page size, the size that the system gives a section of the paging file and that the host checks (core
// docs/spec/native-surfaces.md#image-frames-on-windows); the frame and the host use its first width x 4 x height bytes.
// CreateDIBSection maps that section as a top-down 32-bit DIB, so its rows are width x 4 bytes, top row first, without
// padding, in the byte order B, G, R, X. GDI leaves the fourth byte of the pixels that it draws undefined, so the draw sets
// it to 255 at its end: every pixel of a frame is opaque, and an opaque premultiplied bgra8 pixel equals its straight
// value. Uniscribe shapes the text of each cell and chooses the fallback font of a character that the terminal font lacks
// (ScriptStringAnalyse with SSA_FALLBACK), and the Windows Imaging Component decodes the inline images. Every rectangle
// that the draw computes is in the coordinates of the macOS frame, with the origin at the bottom left, so the frames of all
// platforms report the same render metadata (alacritty-core/src/frame.rs); rect_pixels converts a rectangle to the
// top-left pixels of GDI.
//
// A Windows host copies each frame and has no lease mode, so the frame has one target, the section, and no frame_hold or
// frame_release. A strip frame keeps the strip store and the composition of the Linux frame (platform/linux/frame.c):
// strips keyed by the serialized cells of a row, a draw of the rows that no strip holds, and a composition that copies only
// the row bands whose strips differ from those that the section holds from the last composition.

#define COBJMACROS
#define NOMINMAX

#pragma warning(push, 3)
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <wincodec.h>
#include <usp10.h>
#pragma warning(pop)

#include "frame.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

// The interface identifier of IWICImagingFactory (MIDL_INTERFACE "ec5ec8a9-c395-4314-9c77-54d7a935ff70" of
// wincodec.h), which the SDK declares without a definition in a header.
static const IID FRAME_IID_IWICImagingFactory = {
    0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};

// The font owns the face name that GDI selects and the family name in UTF-8.
struct FrameFont {
    WCHAR face[LF_FACESIZE];
    char *family;
};

// A top-down 32-bit DIB and its pixels.
typedef struct {
    HBITMAP bitmap;
    uint8_t *pixels;
} Surface;

// The serialized cells of a row: the key of a strip.
typedef struct {
    uint8_t *bytes;
    size_t length;
    bool present;
} RowCells;

struct Frame {
    // The section backed by the paging file and the DIB over it, which the draw writes and the host copies.
    HANDLE section;
    Surface target;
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
    // changes whenever a draw fills the slot, so the section knows whether the strip of a band is still the one it holds.
    uint64_t store_epoch;
    uint64_t *slot_versions;
    uint64_t slot_fills;
    uint64_t draws;
    // The overlay of a strip frame: a DIB of the frame size into which the draw composites the inline images over a copy of
    // the strip pixels under them.
    Surface overlay;
    // The configuration that the slots were drawn with and the count of strips that the last draw drew.
    uint8_t *configuration;
    size_t configuration_length;
    uint32_t strips_drawn;
    // The step times of the last draw.
    FrameSteps steps;
    // Whether row_slots holds the strip of each row of the last draw, which ended without an error, so a row that did not
    // change since keeps its strip.
    uint8_t rows_valid;
    // What the last composition left in the section: the store epoch that it composed from (0 when the pixels are
    // unknown), the slot and slot version of each row band, whether it holds the margin, and the rectangles that it applied
    // over the strips.
    uint64_t target_epoch;
    uint32_t band_count;
    uint32_t *band_slots;
    uint64_t *band_versions;
    uint8_t margin_held;
    uint8_t *target_rects;
    size_t target_rects_length;
    // The objects that every draw of the frame uses, made at the first draw and again when what they are made from changes:
    // the memory device context with the DIB of the section selected into it, and the GDI font at the family and size of
    // the metrics, selected into that context, with the underline metrics of that font. paint_creations counts them.
    HDC dc;
    HGDIOBJ previous_bitmap;
    HGDIOBJ previous_font;
    HFONT font;
    char *font_family;
    double font_size;
    double underline_position;
    double underline_thickness;
    uint32_t paint_creations;
};

static uint64_t monotonic_ns(void) {
    LARGE_INTEGER counter;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    uint64_t ticks = (uint64_t)counter.QuadPart;
    uint64_t per_second = (uint64_t)frequency.QuadPart;
    // The whole seconds and the rest apart, so the product does not overflow.
    return ticks / per_second * 1000000000ULL + ticks % per_second * 1000000000ULL / per_second;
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

// A rectangle of rows y and columns x in the coordinates of the frame with the origin at the bottom left. Its name is
// neither Rect nor FrameRect, which windows.h declares as functions.
typedef struct {
    double x;
    double y;
    double width;
    double height;
} AlacrittyFrameRect;

static AlacrittyFrameRect rect_make(double x, double y, double width, double height) {
    AlacrittyFrameRect rect;
    rect.x = x;
    rect.y = y;
    rect.width = width;
    rect.height = height;
    return rect;
}

// The pixels of a rectangle given in the bottom-left coordinates of the draw: those whose centres it contains, on its
// left and top edges but not on its right and bottom edges, clamped to the frame.
static RECT rect_pixels(const Frame *frame, AlacrittyFrameRect rect) {
    double top = (double)frame->height - rect.y - rect.height;
    RECT pixels;
    pixels.left = (LONG)fmin(fmax(ceil(rect.x - 0.5), 0.0), (double)frame->width);
    pixels.top = (LONG)fmin(fmax(ceil(top - 0.5), 0.0), (double)frame->height);
    pixels.right = (LONG)fmin(fmax(ceil(rect.x + rect.width - 0.5), 0.0), (double)frame->width);
    pixels.bottom = (LONG)fmin(fmax(ceil(top + rect.height - 0.5), 0.0), (double)frame->height);
    return pixels;
}

static RECT rect_intersect(RECT a, RECT b) {
    RECT result;
    result.left = a.left > b.left ? a.left : b.left;
    result.top = a.top > b.top ? a.top : b.top;
    result.right = a.right < b.right ? a.right : b.right;
    result.bottom = a.bottom < b.bottom ? a.bottom : b.bottom;
    return result;
}

static RECT frame_box(const Frame *frame) {
    RECT box;
    box.left = 0;
    box.top = 0;
    box.right = (LONG)frame->width;
    box.bottom = (LONG)frame->height;
    return box;
}

// Fills the pixels of rect within clip with a color, or with one minus each pixel for a difference fill, as the
// difference with white gives. It writes the pixels directly, after GDI finished the drawing that it batched.
static void pixels_fill(const Frame *frame, uint8_t *pixels, AlacrittyFrameRect rect, RECT clip, const uint8_t rgb[3],
                        bool difference) {
    RECT area = rect_intersect(rect_pixels(frame, rect), clip);
    if (area.right <= area.left || area.bottom <= area.top) return;
    GdiFlush();
    size_t bytes_per_row = (size_t)frame->width * 4;
    for (LONG y = area.top; y < area.bottom; y++) {
        uint8_t *row = pixels + (size_t)y * bytes_per_row;
        for (LONG x = area.left; x < area.right; x++) {
            uint8_t *pixel = row + (size_t)x * 4;
            if (difference) {
                pixel[0] = (uint8_t)(255 - pixel[0]);
                pixel[1] = (uint8_t)(255 - pixel[1]);
                pixel[2] = (uint8_t)(255 - pixel[2]);
            } else {
                pixel[0] = rgb[2];
                pixel[1] = rgb[1];
                pixel[2] = rgb[0];
            }
            pixel[3] = 255;
        }
    }
}

// Makes the pixels of the rows from top to bottom opaque, after GDI finished its drawing.
static void pixels_opaque(const Frame *frame, uint8_t *pixels, uint32_t top, uint32_t bottom) {
    GdiFlush();
    size_t bytes_per_row = (size_t)frame->width * 4;
    for (uint32_t y = top; y < bottom && y < frame->height; y++) {
        uint8_t *row = pixels + (size_t)y * bytes_per_row;
        for (uint32_t x = 0; x < frame->width; x++) row[(size_t)x * 4 + 3] = 255;
    }
}

// Creates a top-down 32-bit DIB of the given size over the section, or over memory of its own when section is NULL.
static bool surface_create(Surface *surface, uint32_t width, uint32_t height, HANDLE section) {
    BITMAPINFO info;
    memset(&info, 0, sizeof(info));
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = (LONG)width;
    // A negative height makes the DIB top-down: its first row is the top row.
    info.bmiHeader.biHeight = -(LONG)height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP bitmap = CreateDIBSection(NULL, &info, DIB_RGB_COLORS, &bits, section, 0);
    if (!bitmap) return false;
    if (!bits) {
        DeleteObject(bitmap);
        return false;
    }
    surface->bitmap = bitmap;
    surface->pixels = bits;
    return true;
}

static void surface_destroy(Surface *surface) {
    if (surface->bitmap) DeleteObject(surface->bitmap);
    surface->bitmap = NULL;
    surface->pixels = NULL;
}

// A memory device context with a surface and a font selected into it, for the time of one paint.
typedef struct {
    HDC dc;
    HGDIOBJ previous_bitmap;
    HGDIOBJ previous_font;
} Painter;

static bool selected(HGDIOBJ previous) {
    return previous != NULL && previous != HGDI_ERROR;
}

static void painter_end(Painter *painter) {
    if (!painter->dc) return;
    GdiFlush();
    if (selected(painter->previous_font)) SelectObject(painter->dc, painter->previous_font);
    if (selected(painter->previous_bitmap)) SelectObject(painter->dc, painter->previous_bitmap);
    DeleteDC(painter->dc);
    painter->dc = NULL;
}

static bool painter_begin(Painter *painter, HBITMAP bitmap, HFONT font) {
    painter->previous_bitmap = NULL;
    painter->previous_font = NULL;
    painter->dc = CreateCompatibleDC(NULL);
    if (!painter->dc) return false;
    painter->previous_bitmap = SelectObject(painter->dc, bitmap);
    if (!selected(painter->previous_bitmap)) {
        painter_end(painter);
        return false;
    }
    if (font) {
        painter->previous_font = SelectObject(painter->dc, font);
        if (!selected(painter->previous_font)) {
            painter_end(painter);
            return false;
        }
    }
    SetBkMode(painter->dc, TRANSPARENT);
    SetTextAlign(painter->dc, TA_TOP | TA_LEFT | TA_NOUPDATECP);
    return true;
}

// Creates the frame memory of a frame of the given size: the section backed by the paging file and the DIB over it.
// Returns false on failure, with nothing left open.
static bool frame_target_create(Frame *frame) {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uint64_t page = system.dwPageSize;
    uint64_t size = ((uint64_t)frame->width * 4 * frame->height + page - 1) / page * page;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(size >> 32),
                                        (DWORD)(size & 0xffffffffu), NULL);
    if (!section) return false;
    if (!surface_create(&frame->target, frame->width, frame->height, section)) {
        CloseHandle(section);
        return false;
    }
    frame->section = section;
    return true;
}

static Frame *frame_create(uint32_t width_px, uint32_t height_px) {
    // The host checks a width and height from 1 to 32767 (core docs/spec/native-surfaces.md#image-frames-on-windows).
    if (width_px == 0 || height_px == 0 || width_px > 32767 || height_px > 32767) return NULL;
    Frame *frame = calloc(1, sizeof(Frame));
    if (!frame) return NULL;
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
    if (!surface_create(&frame->overlay, width_px, height_px, NULL)) {
        frame_drop(frame);
        return NULL;
    }
    return frame;
}

void *frame_section(Frame *frame) {
    return frame ? frame->section : NULL;
}

// A decoded inline image: premultiplied B, G, R, A rows, top row first, without padding.
typedef struct {
    uint32_t width;
    uint32_t height;
    uint8_t *pixels;
} Picture;

static void picture_free(Picture *picture) {
    free(picture->pixels);
    picture->pixels = NULL;
}

// Decodes the first frame of the data with the Windows Imaging Component into premultiplied BGRA. Returns false when the
// data is missing or does not decode. The call initializes COM on its thread for the time of the decode, unless the
// thread already holds a single-threaded apartment, in which the decoder also runs.
static bool picture_decode(const uint8_t *data, size_t length, Picture *picture) {
    if (!data || length == 0 || length > MAXDWORD) return false;
    HRESULT initialized = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return false;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *source = NULL;
    IWICFormatConverter *converter = NULL;
    bool decoded = false;
    HRESULT result = CoCreateInstance(&CLSID_WICImagingFactory1, NULL, CLSCTX_INPROC_SERVER,
                                      &FRAME_IID_IWICImagingFactory, (void **)&factory);
    if (SUCCEEDED(result)) result = IWICImagingFactory_CreateStream(factory, &stream);
    if (SUCCEEDED(result)) result = IWICStream_InitializeFromMemory(stream, (BYTE *)data, (DWORD)length);
    if (SUCCEEDED(result)) {
        result = IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL,
                                                            WICDecodeMetadataCacheOnDemand, &decoder);
    }
    if (SUCCEEDED(result)) result = IWICBitmapDecoder_GetFrame(decoder, 0, &source);
    if (SUCCEEDED(result)) result = IWICImagingFactory_CreateFormatConverter(factory, &converter);
    if (SUCCEEDED(result)) {
        result = IWICFormatConverter_Initialize(converter, (IWICBitmapSource *)source, &GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
    }
    UINT width = 0;
    UINT height = 0;
    if (SUCCEEDED(result)) result = IWICFormatConverter_GetSize(converter, &width, &height);
    // A DIB of 32767 x 32767 pixels is the largest that the draw paints, as a cairo image surface is on Linux.
    if (SUCCEEDED(result) && width > 0 && height > 0 && width <= 32767 && height <= 32767) {
        size_t size = (size_t)width * 4 * height;
        uint8_t *pixels = malloc(size);
        if (pixels && SUCCEEDED(IWICFormatConverter_CopyPixels(converter, NULL, width * 4, (UINT)size, pixels))) {
            picture->width = width;
            picture->height = height;
            picture->pixels = pixels;
            decoded = true;
        } else {
            free(pixels);
        }
    }
    if (converter) IWICFormatConverter_Release(converter);
    if (source) IWICBitmapFrameDecode_Release(source);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (SUCCEEDED(initialized)) CoUninitialize();
    return decoded;
}

// The size at which a frame draws an image. False when the image has no area at that size.
static bool inline_image_drawn_size(const Picture *picture, uint32_t requested_width, uint32_t requested_height,
                                    uint8_t preserve_aspect_ratio, double *drawn_width, double *drawn_height) {
    double natural_width = picture->width;
    double natural_height = picture->height;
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
    Picture picture = {0};
    if (!picture_decode(data, length, &picture)) return 0;
    double size[2] = {0, 0};
    bool drawable = inline_image_drawn_size(&picture, width, height, preserve_aspect_ratio, &size[0], &size[1]);
    picture_free(&picture);
    if (!drawable) return 0;
    *drawn_height = (uint32_t)ceil(size[1]);
    return 1;
}

// An image whose origin is past the frame has no pixel to draw. Both draws skip it.
static bool inline_image_outside(const Frame *frame, const InlineImageRaster *raster) {
    return raster->x >= frame->width || (int64_t)raster->y >= (int64_t)frame->height;
}

// Decodes an inline image and gives the size at which the frame draws it, or returns false when the data is missing or
// does not decode. Both draws use it, so they refuse and size the same images.
static bool inline_image_decode(const InlineImageRaster *raster, Picture *picture, double *drawn_width,
                                double *drawn_height) {
    if (!picture_decode(raster->data, raster->data_len, picture)) return false;
    if (!inline_image_drawn_size(picture, raster->width, raster->height, raster->preserve_aspect_ratio, drawn_width,
                                 drawn_height)) {
        picture_free(picture);
        return false;
    }
    return true;
}

// Paints an image scaled to its drawn size with its top left at (x, y) of the top-left pixels of the device context,
// over the pixels under it. Returns false when GDI fails.
static bool picture_paint(HDC dc, const Picture *picture, double x, double y, double width, double height) {
    Surface source = {0};
    if (!surface_create(&source, picture->width, picture->height, NULL)) return false;
    memcpy(source.pixels, picture->pixels, (size_t)picture->width * 4 * picture->height);
    Painter painter;
    if (!painter_begin(&painter, source.bitmap, NULL)) {
        surface_destroy(&source);
        return false;
    }
    BLENDFUNCTION blend;
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    int left = (int)lround(x);
    int top = (int)lround(y);
    int right = (int)lround(x + width);
    int bottom = (int)lround(y + height);
    if (right <= left) right = left + 1;
    if (bottom <= top) bottom = top + 1;
    BOOL painted = AlphaBlend(dc, left, top, right - left, bottom - top, painter.dc, 0, 0, (int)picture->width,
                              (int)picture->height, blend);
    painter_end(&painter);
    surface_destroy(&source);
    return painted != FALSE;
}

// Converts UTF-8 text to UTF-16. The caller frees chars. Returns false for text that is not UTF-8.
typedef struct {
    WCHAR *chars;
    int length;
} Utf16;

static bool utf16_from(const uint8_t *text, uint32_t length, Utf16 *out) {
    if (length > INT_MAX) return false;
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)length, NULL, 0);
    if (needed <= 0) return false;
    WCHAR *chars = malloc(sizeof(WCHAR) * (size_t)needed);
    if (!chars) return false;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)length, chars, needed) != needed) {
        free(chars);
        return false;
    }
    out->chars = chars;
    out->length = needed;
    return true;
}

// The GDI font of a terminal font at a size in device pixels: the em height of the font is the size, as the absolute
// size of pango is on Linux. Grayscale antialiasing keeps the three channels of a pixel equal in their coverage, which
// the subpixel antialiasing of ClearType does not.
static HFONT font_create(const FrameFont *font, double size) {
    LONG em = (LONG)lround(size);
    if (em < 1) em = 1;
    return CreateFontW(-em, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, font->face);
}

// The underline of the font selected into the device context: the middle of the underline above the baseline and its
// thickness, as CoreText states them. The outline metrics state the position of its top, as pango does.
static bool underline_metrics(HDC dc, double *position, double *thickness) {
    UINT size = GetOutlineTextMetricsW(dc, 0, NULL);
    if (size == 0) return false;
    OUTLINETEXTMETRICW *metrics = malloc(size);
    if (!metrics) return false;
    bool read = GetOutlineTextMetricsW(dc, size, metrics) != 0;
    if (read) {
        *thickness = (double)metrics->otmsUnderscoreSize;
        *position = (double)metrics->otmsUnderscorePosition - *thickness / 2;
    }
    free(metrics);
    return read;
}

// The shaped text of a cell in the font of the device context and its fallback fonts.
static bool text_shape(HDC dc, const Utf16 *text, SCRIPT_STRING_ANALYSIS *analysis) {
    *analysis = NULL;
    HRESULT result = ScriptStringAnalyse(dc, text->chars, text->length, text->length * 3 / 2 + 16, -1,
                                         SSA_GLYPHS | SSA_FALLBACK, 0, NULL, NULL, NULL, NULL, NULL, analysis);
    return SUCCEEDED(result);
}

#ifdef SOKSAK_DIAGNOSTICS
static void store_cell_bounds(RenderCell *cell, AlacrittyFrameRect bounds) {
    if (!cell || bounds.width <= 0 || bounds.height <= 0) return;
    cell->has_ink = 1;
    cell->ink_x = bounds.x;
    cell->ink_y = bounds.y;
    cell->ink_width = bounds.width;
    cell->ink_height = bounds.height;
}

// The count of fonts that draw the text: the terminal font when it has a glyph of a character, and a fallback font when
// it lacks one, as the runs of pango and CoreText count them.
static uint32_t text_font_runs(HDC dc, const Utf16 *text) {
    WORD *glyphs = malloc(sizeof(WORD) * (size_t)text->length);
    if (!glyphs) return 0;
    uint32_t runs = 0;
    if (GetGlyphIndicesW(dc, text->chars, text->length, glyphs, GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR) {
        bool present = false;
        bool missing = false;
        for (int i = 0; i < text->length; i++) {
            if (glyphs[i] == 0xffff) {
                missing = true;
            } else {
                present = true;
            }
        }
        runs = (present ? 1u : 0u) + (missing ? 1u : 0u);
    }
    free(glyphs);
    return runs;
}

// Measures the ink of text drawn at (x, y) of the top-left pixels of the frame: it draws the text alone in white on
// black into a scratch DIB with a margin of span on each side and returns the pixels that the draw changed, in the
// bottom-left coordinates of the frame. GDI states no ink bounds of a run with fallback fonts, so the drawn pixels are
// the measure. Returns false when GDI fails.
static bool text_ink(const Frame *frame, HFONT font, const Utf16 *text, int x, int y, int span, AlacrittyFrameRect *ink) {
    *ink = rect_make(0, 0, 0, 0);
    int margin = span;
    int width = span * 3;
    int height = span * 3;
    Surface scratch = {0};
    if (!surface_create(&scratch, (uint32_t)width, (uint32_t)height, NULL)) return false;
    Painter painter;
    if (!painter_begin(&painter, scratch.bitmap, font)) {
        surface_destroy(&scratch);
        return false;
    }
    SetTextColor(painter.dc, RGB(255, 255, 255));
    SCRIPT_STRING_ANALYSIS analysis = NULL;
    bool drawn = text_shape(painter.dc, text, &analysis) &&
                 SUCCEEDED(ScriptStringOut(analysis, margin, margin, 0, NULL, 0, 0, FALSE));
    if (analysis) ScriptStringFree(&analysis);
    painter_end(&painter);
    if (drawn) {
        int left = width;
        int top = height;
        int right = -1;
        int bottom = -1;
        for (int row = 0; row < height; row++) {
            const uint8_t *line = scratch.pixels + (size_t)row * (size_t)width * 4;
            for (int col = 0; col < width; col++) {
                const uint8_t *pixel = line + (size_t)col * 4;
                if (pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0) continue;
                if (col < left) left = col;
                if (col > right) right = col;
                if (row < top) top = row;
                if (row > bottom) bottom = row;
            }
        }
        if (right >= left && bottom >= top) {
            double ink_left = (double)x - margin + left;
            double ink_top = (double)y - margin + top;
            double ink_height = (double)(bottom - top + 1);
            *ink = rect_make(ink_left, (double)frame->height - ink_top - ink_height, (double)(right - left + 1),
                             ink_height);
        }
    }
    surface_destroy(&scratch);
    return drawn;
}
#endif

int frame_draw(Frame *frame, Screen *screen, Metrics *metrics) {
    return frame_draw_with_inline_images(frame, screen, metrics, NULL, 0, NULL);
}

// Drops the device context and the font, so the next draw makes them again with the initial state.
static void frame_paint_abort(Frame *frame) {
    if (frame->dc) {
        GdiFlush();
        if (selected(frame->previous_font)) SelectObject(frame->dc, frame->previous_font);
        if (selected(frame->previous_bitmap)) SelectObject(frame->dc, frame->previous_bitmap);
        DeleteDC(frame->dc);
    }
    if (frame->font) DeleteObject(frame->font);
    free(frame->font_family);
    frame->dc = NULL;
    frame->previous_bitmap = NULL;
    frame->previous_font = NULL;
    frame->font = NULL;
    frame->font_family = NULL;
}

// Makes the device context with the DIB of the section selected into it when the frame has none. Returns -1 when it
// cannot be made.
static int frame_paint_context(Frame *frame) {
    if (frame->dc) return 0;
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return -1;
    HGDIOBJ previous = SelectObject(dc, frame->target.bitmap);
    if (!selected(previous)) {
        DeleteDC(dc);
        return -1;
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextAlign(dc, TA_TOP | TA_LEFT | TA_NOUPDATECP);
    frame->dc = dc;
    frame->previous_bitmap = previous;
    frame->paint_creations++;
    return 0;
}

// Makes the GDI font of the metrics at their size, with its underline metrics, when the family or the size differs from
// the kept font, and selects it into the device context. Returns -1 when it cannot be made.
static int frame_paint_font(Frame *frame, Metrics *metrics) {
    if (!metrics->font) return -1;
    if (frame->font && frame->font_family && frame->font_size == metrics->font_size &&
        strcmp(frame->font_family, metrics->font->family) == 0) {
        return 0;
    }
    HFONT font = font_create(metrics->font, metrics->font_size);
    if (!font) return -1;
    HGDIOBJ previous = SelectObject(frame->dc, font);
    if (!selected(previous)) {
        DeleteObject(font);
        return -1;
    }
    // The first font replaces the font of a new context, which the context gets back before it is deleted; a later font
    // replaces the kept one, which is deleted.
    if (frame->font) {
        DeleteObject(frame->font);
    } else {
        frame->previous_font = previous;
    }
    frame->font = font;
    frame->paint_creations++;
    free(frame->font_family);
    frame->font_family = NULL;
    if (!underline_metrics(frame->dc, &frame->underline_position, &frame->underline_thickness)) return -1;
    // The family is kept last, so a font without underline metrics is made again by the next draw.
    frame->font_family = _strdup(metrics->font->family);
    if (!frame->font_family) return -1;
    frame->font_size = metrics->font_size;
    return 0;
}

// Draws the screen with GDI and Uniscribe into the section. Without a row selection it draws the whole frame: the
// background, every cell, the inline images and the cursor. With a selection (one flag per screen row) it draws only the
// selected rows, each from a fill of its row box with the default background, as the strips of a strip frame, and the
// margin below the rows; the frame then composes the images and the cursor itself. The draw leaves the state of the
// device context as it found it, but for the text color.
//
// Each row is clipped to its row box, so ink that extends above or below its row stays in that row and a row has the same
// pixels wherever it lies; the strip frame keeps the rows as separate strips and shows the same pixels.
static int frame_draw_gdi(Frame *frame, Screen *screen, Metrics *metrics, InlineImageRaster *images,
                          uint32_t image_count, RenderOutput *render_output, const uint8_t *rows) {
#ifdef SOKSAK_DIAGNOSTICS
    if (render_output && (!render_output->cells || render_output->cell_capacity < screen->cell_count)) return -1;
#else
    (void)render_output;
#endif
    if (!metrics->font) return -1;
    if (frame_paint_context(frame) != 0 || frame_paint_font(frame, metrics) != 0) {
        frame_paint_abort(frame);
        return -1;
    }
    HDC dc = frame->dc;
    int result = -1;
    int64_t clipped_row = -1;
    uint8_t *pixels = frame->target.pixels;
    RECT whole = frame_box(frame);
    double descent = metrics->descent;
    double underline_position = frame->underline_position;
    double underline_thickness = frame->underline_thickness;
#ifdef SOKSAK_DIAGNOSTICS
    if (render_output) {
        render_output->cell_count = screen->cell_count;
        render_output->bytes_per_row = (size_t)frame->width * 4;
        render_output->ascent = metrics->ascent;
        render_output->descent = descent;
        render_output->leading = metrics->leading;
        render_output->underline_position = underline_position;
        render_output->underline_thickness = underline_thickness;
    }
#endif

    double rows_height = (double)screen->height * metrics->cell_height;
    if (!rows) {
        pixels_fill(frame, pixels, rect_make(0, 0, frame->width, frame->height), whole, screen->default_background,
                    false);
    } else {
        for (uint32_t row = 0; row < screen->height; row++) {
            if (!rows[row]) continue;
            pixels_fill(frame, pixels,
                        rect_make(0, (double)frame->height - ((double)row + 1.0) * metrics->cell_height, frame->width,
                                  metrics->cell_height),
                        whole, screen->default_background, false);
        }
        // The margin below the rows holds the default background, so the strips cover the whole frame.
        if (rows_height < (double)frame->height) {
            pixels_fill(frame, pixels, rect_make(0, 0, frame->width, (double)frame->height - rows_height), whole,
                        screen->default_background, false);
        }
    }

    RECT row_box = whole;
    for (uint32_t i = 0; i < screen->cell_count; i++) {
        Cell *cell = &screen->cells[i];
        if (rows && (cell->row >= screen->height || !rows[cell->row])) continue;
        double x = cell->col * (double)metrics->cell_width;
        double y = (double)frame->height - ((double)cell->row + 1.0) * metrics->cell_height;
        if ((int64_t)cell->row != clipped_row) {
            if (clipped_row >= 0) RestoreDC(dc, -1);
            clipped_row = -1;
            row_box = rect_pixels(frame, rect_make(0, y, frame->width, metrics->cell_height));
            if (SaveDC(dc) == 0) goto done;
            clipped_row = cell->row;
            if (IntersectClipRect(dc, row_box.left, row_box.top, row_box.right, row_box.bottom) == ERROR) goto done;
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
            pixels_fill(frame, pixels, rect_make(x, y, metrics->cell_width * (double)cell->width, metrics->cell_height),
                        row_box, background, false);
        }

        if (cell->ch_len > 0 && cell->width > 0) {
            if (!cell->ch) goto done;
            // A space draws no ink, so it needs no shaping.
            bool space = cell->ch_len == 1 && cell->ch[0] == ' ';
            if (!space) {
                Utf16 text = {0};
                if (!utf16_from(cell->ch, cell->ch_len, &text)) goto done;
                SCRIPT_STRING_ANALYSIS analysis = NULL;
                if (!text_shape(dc, &text, &analysis)) {
                    free(text.chars);
                    goto done;
                }
                // A wide character narrower than two cells (a fallback font of Hangul, for example) is centred in its
                // two cells without changing its size; a character wider than two cells starts at its cell.
                double offset = 0;
                const SIZE *extent = ScriptString_pSize(analysis);
                if (cell->width == 2 && extent) {
                    double advance = (double)extent->cx;
                    double span = metrics->cell_width * 2.0;
                    if (advance < span) offset = (span - advance) / 2;
                }
                // The baseline is descent above the bottom of the row, and the text starts ascent above it, in the
                // top-left pixels of GDI.
                int text_x = (int)lround(x + offset);
                int text_y = (int)lround((double)frame->height - (y + descent) - metrics->ascent);
                SetTextColor(dc, RGB(foreground[0], foreground[1], foreground[2]));
                bool drawn = SUCCEEDED(ScriptStringOut(analysis, text_x, text_y, 0, NULL, 0, 0, FALSE));
                ScriptStringFree(&analysis);
#ifdef SOKSAK_DIAGNOSTICS
                if (drawn && render_cell) {
                    render_cell->font_run_count = text_font_runs(dc, &text);
                    int span = (int)(metrics->cell_width * (cell->width > 2 ? cell->width : 2) + metrics->cell_height);
                    AlacrittyFrameRect ink;
                    drawn = text_ink(frame, frame->font, &text, text_x, text_y, span, &ink);
                    if (drawn) store_cell_bounds(render_cell, ink);
                }
#endif
                free(text.chars);
                if (!drawn) goto done;
            }
        }

        // The underline spans the whole cell at the underline position and thickness of the font, no thinner than one
        // pixel.
        if (cell->underline && cell->width > 0) {
            double thickness = underline_thickness > 1.0 ? underline_thickness : 1.0;
            double top = y + descent + underline_position - thickness / 2;
            AlacrittyFrameRect underline = rect_make(x, top > y ? top : y, metrics->cell_width * (double)cell->width, thickness);
#ifdef SOKSAK_DIAGNOSTICS
            if (render_cell) {
                render_cell->has_underline = 1;
                render_cell->underline_x = underline.x;
                render_cell->underline_y = underline.y;
                render_cell->underline_width = underline.width;
                render_cell->underline_height = underline.height;
            }
#endif
            pixels_fill(frame, pixels, underline, row_box, foreground, false);
        }
    }
    if (clipped_row >= 0) RestoreDC(dc, -1);
    clipped_row = -1;

    for (uint32_t i = 0; !rows && i < image_count; i++) {
        InlineImageRaster *raster = &images[i];
        if (!raster->visible || inline_image_outside(frame, raster)) continue;
        double width = 0;
        double height = 0;
        Picture picture = {0};
        if (!inline_image_decode(raster, &picture, &width, &height)) goto done;
        bool painted = picture_paint(dc, &picture, raster->x, raster->y, width, height);
        picture_free(&picture);
        if (!painted) goto done;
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
        const uint8_t *color = screen->default_cursor;
        if (screen->cursor_shape == 1) {
            // The underline lies at the bottom of the cell.
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y, cursor_width, 2.0), whole, color, false);
        } else if (screen->cursor_shape == 2) {
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y, 2.0, cursor_height), whole, color, false);
        } else if (screen->cursor_shape == 0) {
            // A block fills its cells whatever the focus; the service already chose the unfocused shape (solid is a
            // block). The difference with white inverts the pixels under it.
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y, cursor_width, cursor_height), whole, color, true);
        } else {
            double edge = 2.0;
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y, cursor_width, edge), whole, color, false);
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y + cursor_height - edge, cursor_width, edge), whole,
                        color, false);
            pixels_fill(frame, pixels, rect_make(cursor_x, cursor_y + edge, edge, cursor_height - 2.0 * edge), whole,
                        color, false);
            pixels_fill(frame, pixels,
                        rect_make(cursor_x + cursor_width - edge, cursor_y + edge, edge, cursor_height - 2.0 * edge),
                        whole, color, false);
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
    result = 0;

done:
    if (clipped_row >= 0) RestoreDC(dc, -1);
    if (result != 0) {
        frame_paint_abort(frame);
        return result;
    }
    if (!rows) {
        pixels_opaque(frame, pixels, 0, frame->height);
        return 0;
    }
    // Only the selected rows and the margin were drawn.
    for (uint32_t row = 0; row < screen->height; row++) {
        if (!rows[row]) continue;
        RECT box = rect_pixels(frame, rect_make(0, (double)frame->height - ((double)row + 1.0) * metrics->cell_height,
                                                frame->width, metrics->cell_height));
        pixels_opaque(frame, pixels, (uint32_t)box.top, (uint32_t)box.bottom);
    }
    if (rows_height < (double)frame->height) pixels_opaque(frame, pixels, (uint32_t)rows_height, frame->height);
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
    uint64_t hash = 0x9E3779B97F4A7C15ULL ^ (uint64_t)length;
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

// Appends a rectangle given in the bottom-left coordinates of the draw, with the pixels that rect_pixels gives.
static void compose_append(Buffer *rects, const Frame *frame, AlacrittyFrameRect rect, const uint8_t rgb[3], ComposeKind kind) {
    RECT pixels = rect_pixels(frame, rect);
    ComposeRect item;
    memset(&item, 0, sizeof(item));
    item.left = (uint32_t)pixels.left;
    item.top = (uint32_t)pixels.top;
    item.right = (uint32_t)pixels.right;
    item.bottom = (uint32_t)pixels.bottom;
    item.bgr[0] = rgb[2];
    item.bgr[1] = rgb[1];
    item.bgr[2] = rgb[0];
    item.kind = kind;
    buffer_append(rects, &item, sizeof(item));
}

// Composites the visible inline images into the overlay: it copies the strip pixels of every image rectangle into the
// overlay first, so a later image that overlaps an earlier one keeps the earlier image under it, then paints every image in
// order as the full draw paints it, and appends the rectangle of each image, limited to the frame, to rects. An image that
// does not decode returns -1.
static int frame_draw_overlay(Frame *frame, InlineImageRaster *images, uint32_t image_count, Buffer *rects) {
    size_t bytes_per_row = (size_t)frame->width * 4;
    Picture *decoded = calloc(image_count, sizeof(Picture));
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
        Picture picture = {0};
        if (!inline_image_decode(raster, &picture, &sizes[i][0], &sizes[i][1])) {
            result = -1;
            break;
        }
        // Above the frame: no row of the image is on the frame.
        if (raster->y + ceil(sizes[i][1]) <= 0) {
            picture_free(&picture);
            continue;
        }
        decoded[i] = picture;
        ComposeRect item;
        memset(&item, 0, sizeof(item));
        item.left = raster->x;
        item.top = (uint32_t)(raster->y > 0 ? raster->y : 0);
        item.right = (uint32_t)fmin((double)frame->width, raster->x + ceil(sizes[i][0]));
        item.bottom = (uint32_t)fmin((double)frame->height, (double)raster->y + ceil(sizes[i][1]));
        item.kind = COMPOSE_OVERLAY;
        for (uint32_t y = item.top; y < item.bottom; y++) {
            memcpy(frame->overlay.pixels + y * bytes_per_row + item.left * 4, strip_row_pixels(frame, y) + item.left * 4,
                   (size_t)(item.right - item.left) * 4);
        }
        buffer_append(rects, &item, sizeof(item));
    }
    size_t last_rect = rects->length / sizeof(ComposeRect);
    if (result == 0 && !rects->failed && last_rect > first_rect) {
        Painter painter;
        if (!painter_begin(&painter, frame->overlay.bitmap, NULL)) {
            result = -1;
        } else {
            for (uint32_t i = 0; result == 0 && i < image_count; i++) {
                if (decoded[i].pixels &&
                    !picture_paint(painter.dc, &decoded[i], images[i].x, images[i].y, sizes[i][0], sizes[i][1])) {
                    result = -1;
                }
            }
            painter_end(&painter);
        }
        // AlphaBlend computes the alpha of the result in steps that can leave an opaque pixel at 254.
        const ComposeRect *items = (const ComposeRect *)rects->bytes;
        for (size_t r = first_rect; result == 0 && r < last_rect; r++) {
            for (uint32_t y = items[r].top; y < items[r].bottom; y++) {
                uint8_t *row = frame->overlay.pixels + y * bytes_per_row;
                for (uint32_t x = items[r].left; x < items[r].right; x++) row[(size_t)x * 4 + 3] = 255;
            }
        }
    }
    for (uint32_t i = 0; i < image_count; i++) picture_free(&decoded[i]);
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

// Copies into the section the strip of each row band whose strip differs from the one that the section holds from the
// last composition, every band under the rectangles of that composition and of this one, and the margin when the section
// does not hold it; then applies the rectangles. Returns -1 when memory runs out, and leaves the pixels of the section
// unknown.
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
    uint8_t margin = (uint8_t)(!known || !frame->margin_held);
    for (uint32_t band = 0; band < band_count; band++) {
        uint32_t slot = frame->row_slots[band];
        needed[band] =
            (uint8_t)(!known || frame->band_slots[band] != slot || frame->band_versions[band] != frame->slot_versions[slot]);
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

    // The composition writes the section outside GDI, after GDI finished the drawing that it batched.
    GdiFlush();
    uint8_t *pixels = frame->target.pixels;
    size_t bytes_per_row = (size_t)frame->width * 4;
    uint32_t composed = 0;
    for (uint32_t band = 0; band < band_count; band++) {
        if (!needed[band]) continue;
        composed++;
        uint32_t end = (band + 1) * frame->slot_height;
        uint32_t bottom = end < frame->margin_top ? end : frame->margin_top;
        for (uint32_t y = band * frame->slot_height; y < bottom; y++) {
            memcpy(pixels + y * bytes_per_row, strip_row_pixels(frame, y), bytes_per_row);
        }
    }
    for (uint32_t y = frame->margin_top; margin && y < frame->height; y++) {
        memcpy(pixels + y * bytes_per_row, strip_row_pixels(frame, y), bytes_per_row);
    }
    frame->steps.composed = composed;
    // A rectangle is applied over the pixel rows that this composition copied; a row that it did not copy holds the same
    // rectangles from the last composition, and a difference fill applied twice would undo itself.
    const ComposeRect *items = (const ComposeRect *)rects->bytes;
    for (size_t i = 0; i < rects->length / sizeof(ComposeRect); i++) {
        const ComposeRect *rect = &items[i];
        for (uint32_t y = rect->top; y < rect->bottom; y++) {
            if (y < frame->margin_top ? !needed[y / frame->slot_height] : !margin) continue;
            uint8_t *row = pixels + y * bytes_per_row;
            if (rect->kind == COMPOSE_OVERLAY) {
                memcpy(row + rect->left * 4, frame->overlay.pixels + y * bytes_per_row + rect->left * 4,
                       (size_t)(rect->right - rect->left) * 4);
                continue;
            }
            for (uint32_t x = rect->left; x < rect->right; x++) {
                uint8_t *pixel = row + x * 4;
                for (int channel = 0; channel < 3; channel++) {
                    pixel[channel] =
                        rect->kind == COMPOSE_FILL ? rect->bgr[channel] : (uint8_t)(255 - pixel[channel]);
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

// Copies the pixel rows of each row that the draw drew from the section into its slot, and the margin when the store has
// none.
static void strip_store_fill(Frame *frame, const uint8_t *rows, uint32_t row_count) {
    GdiFlush();
    const uint8_t *pixels = frame->target.pixels;
    size_t pixel_row = (size_t)frame->width * 4;
    for (uint32_t row = 0; row < row_count; row++) {
        if (!rows[row]) continue;
        uint32_t slot = frame->row_slots[row];
        uint32_t top = row * frame->slot_height;
        for (uint32_t y = 0; y < frame->slot_filled[slot]; y++) {
            memcpy(frame->store + slot * frame->slot_bytes + y * pixel_row, pixels + (size_t)(top + y) * pixel_row,
                   pixel_row);
        }
    }
    if (!frame->margin_filled) {
        for (uint32_t y = frame->margin_top; y < frame->height; y++) {
            memcpy(frame->margin + (size_t)(y - frame->margin_top) * pixel_row, pixels + (size_t)y * pixel_row,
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
// loop of the full draw draws the rows whose cells no slot holds into the section, and their pixels fill new slots.
// frame_compose copies the strip of each row and the margin below the rows into the section, copies the inline images that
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
        uint8_t flags[4];
        flags[0] = cell->has_fg;
        flags[1] = cell->has_bg;
        flags[2] = cell->inverse;
        flags[3] = cell->underline;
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
        int result = frame_draw_gdi(frame, screen, metrics, NULL, 0, NULL, rows);
        if (result != 0) {
            // A slot that the draw did not fill holds unknown pixels, and the draw wrote the section, so the next draw draws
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
    memset(&frame->steps, 0, sizeof(frame->steps));
    // The one target of the frame is the section: identifier 0, never held or in use.
    frame->steps.targets = 1;
    if (frame->strip) return frame_draw_strips(frame, screen, metrics, images, image_count, render_output);
    uint64_t started = monotonic_ns();
    int result = frame_draw_gdi(frame, screen, metrics, images, image_count, render_output, NULL);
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
    // The section stays open until the DIB that maps it is deleted.
    surface_destroy(&frame->target);
    if (frame->section) CloseHandle(frame->section);
    strip_store_free(frame);
    surface_destroy(&frame->overlay);
    free(frame->configuration);
    free(frame->band_slots);
    free(frame->band_versions);
    free(frame->target_rects);
    free(frame);
}

// The search of an installed font family by its name.
typedef struct {
    const WCHAR *wanted;
    WCHAR found[LF_FACESIZE];
    bool matched;
} FontSearch;

static int CALLBACK font_found(const LOGFONTW *logical, const TEXTMETRICW *metric, DWORD type, LPARAM data) {
    (void)metric;
    FontSearch *search = (FontSearch *)data;
    // A raster font has no outline metrics, which the underline of the draw reads.
    if (type & RASTER_FONTTYPE) return 1;
    if (_wcsicmp(logical->lfFaceName, search->wanted) != 0) return 1;
    wcsncpy_s(search->found, LF_FACESIZE, logical->lfFaceName, _TRUNCATE);
    search->matched = true;
    return 0;
}

// The installed outline font whose family name equals wanted, ignoring case as GDI does, or NULL. GDI selects a family
// by a face name of at most LF_FACESIZE - 1 characters, so a longer name is not installed for the draw.
static FrameFont *font_installed(const WCHAR *wanted) {
    size_t length = wcslen(wanted);
    if (length == 0 || length >= LF_FACESIZE) return NULL;
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return NULL;
    LOGFONTW logical;
    memset(&logical, 0, sizeof(logical));
    logical.lfCharSet = DEFAULT_CHARSET;
    wcsncpy_s(logical.lfFaceName, LF_FACESIZE, wanted, _TRUNCATE);
    FontSearch search;
    memset(&search, 0, sizeof(search));
    search.wanted = wanted;
    EnumFontFamiliesExW(dc, &logical, font_found, (LPARAM)&search, 0);
    DeleteDC(dc);
    if (!search.matched) return NULL;
    int needed = WideCharToMultiByte(CP_UTF8, 0, search.found, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) return NULL;
    FrameFont *font = calloc(1, sizeof(FrameFont));
    char *family = malloc((size_t)needed);
    if (!font || !family ||
        WideCharToMultiByte(CP_UTF8, 0, search.found, -1, family, needed, NULL, NULL) != needed) {
        free(font);
        free(family);
        return NULL;
    }
    wcsncpy_s(font->face, LF_FACESIZE, search.found, _TRUNCATE);
    font->family = family;
    return font;
}

FrameFont *frame_font_system_monospace(void) {
    // Windows keeps no fixed-pitch font of the user; the font of the console of Windows is Consolas, which every
    // installation of Windows since Vista carries.
    return font_installed(L"Consolas");
}

FrameFont *frame_font_named(const char *family) {
    if (!family || family[0] == '\0') return NULL;
    Utf16 wanted = {0};
    size_t length = strlen(family);
    if (length > UINT32_MAX || !utf16_from((const uint8_t *)family, (uint32_t)length, &wanted)) return NULL;
    WCHAR *terminated = realloc(wanted.chars, sizeof(WCHAR) * ((size_t)wanted.length + 1));
    if (!terminated) {
        free(wanted.chars);
        return NULL;
    }
    terminated[wanted.length] = L'\0';
    FrameFont *font = font_installed(terminated);
    free(terminated);
    return font;
}

char *frame_font_family(const FrameFont *font) {
    if (!font) return NULL;
    return _strdup(font->family);
}

void frame_font_drop(FrameFont *font) {
    if (!font) return;
    free(font->family);
    free(font);
}

Metrics frame_metrics(const FrameFont *frame_font, double font_size, double scale) {
    Metrics metrics;
    memset(&metrics, 0, sizeof(metrics));
    if (!frame_font) return metrics;
    double scaled_font_size = font_size * scale;
    HFONT font = font_create(frame_font, scaled_font_size);
    if (!font) return metrics;
    HDC dc = CreateCompatibleDC(NULL);
    HGDIOBJ previous = dc ? SelectObject(dc, font) : NULL;
    if (selected(previous)) {
        TEXTMETRICW text_metrics;
        SIZE extent;
        // The cell width is the advance of 'M'; the height of a line is the ascent, the descent and the external leading
        // of the font, and the leading is that gap.
        if (GetTextMetricsW(dc, &text_metrics) && GetTextExtentPoint32W(dc, L"M", 1, &extent)) {
            metrics.cell_width = (uint32_t)extent.cx;
            metrics.ascent = (double)text_metrics.tmAscent;
            metrics.descent = (double)text_metrics.tmDescent;
            metrics.leading = (double)text_metrics.tmExternalLeading;
            metrics.cell_height = (uint32_t)ceil(metrics.ascent + metrics.descent + metrics.leading);
            metrics.font_size = scaled_font_size;
            metrics.font = frame_font;
        }
        SelectObject(dc, previous);
    }
    if (dc) DeleteDC(dc);
    DeleteObject(font);
    return metrics;
}

int frame_pixel(Frame *frame, uint32_t x, uint32_t y, uint8_t *out) {
    if (!frame || !frame->target.pixels || !out) return -1;
    if (x >= frame->width || y >= frame->height) return -1;
    GdiFlush();
    const uint8_t *pixel = frame->target.pixels + (size_t)y * frame->width * 4 + (size_t)x * 4;
    memcpy(out, pixel, 4);
    return 0;
}

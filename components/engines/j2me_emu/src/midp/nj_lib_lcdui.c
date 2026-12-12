/*
 * nano_j2me - nj_lib_lcdui.c
 *
 * javax.microedition.lcdui - the whole user-interface toolkit.
 *
 * ============================================================================
 *  HOW THIS MODULE IS PUT TOGETHER
 * ============================================================================
 *
 * In real MIDP every widget is a Java class with fields and methods; here each
 * one is an ordinary VM object whose fields are declared in the builtin class
 * tables below.  That gives three things this port needs:
 *
 *   - the GC owns the UI.  There is no side table to free and no lifetime to
 *     get wrong: an Image *is* an int[] of ARGB pixels, a Graphics *is* a set
 *     of transform fields, a Form *is* an Item[].
 *   - STATE PLACEMENT.  Every byte of mutable state lives in a Java field or in
 *     the VM (vm->screen, vm->fonts, vm->midp_flags, ...).  The module has no
 *     file-scope variables at all, so create -> run -> destroy -> create leaves
 *     nothing behind (tools/check_no_statics.sh enforces this).
 *   - the field names are the ABI other MIDP modules (the game package, the
 *     MIDlet lifecycle, the runner) code against, exactly as fixed by
 *     src/midp/nj_midp.h.
 *
 * DRAWING.  A Java Graphics is a *serialised* nj_gfx: every call rebuilds an
 * nj_gfx on the C stack from the transform fields, points it at
 * nj_midp_surface(target), runs one nj_gfx primitive and writes the mutated
 * fields back.  Nothing is cached, so a Graphics stays valid across GC moves,
 * class reloads and a complete VM teardown.
 *
 * PAINTING.  nj_midp_paint() owns the frame: it makes sure the current
 * Displayable has a backing store, gets the application to draw into it
 * (paint() for a Canvas, a built-in widget renderer for Form/List/TextBox/
 * Alert) and blits the result into the VM framebuffer, which is then handed to
 * the port with display_present().
 */
#include "nj_midp.h"
#include <stdlib.h>
#include "nj2me/nj_gfx.h"
#include "nj2me/nj_png.h"
#include "nj2me/nj_codec.h"

#if NJ_USE_LIBC
#  include <string.h>
#endif

#define NJFN(name) NJ_NATIVE_FN(name)
#define NJ_UNUSED(x) ((void)(x))

/* ------------------------------------------------------------------ */
/* Descriptors used constantly                                         */
/* ------------------------------------------------------------------ */
#define D_INT     "I"
#define D_BOOL    "Z"
#define D_STR     "Ljava/lang/String;"
#define D_OBJ     "Ljava/lang/Object;"
#define D_IMAGE   "Ljavax/microedition/lcdui/Image;"
#define D_FONT    "Ljavax/microedition/lcdui/Font;"
#define D_GFX     "Ljavax/microedition/lcdui/Graphics;"
#define D_CMD     "Ljavax/microedition/lcdui/Command;"
#define D_TICKER  "Ljavax/microedition/lcdui/Ticker;"
#define D_ITEM    "Ljavax/microedition/lcdui/Item;"
#define D_ITEMARR "[Ljavax/microedition/lcdui/Item;"
#define D_IMGARR  "[Ljavax/microedition/lcdui/Image;"
#define D_STRARR  "[Ljava/lang/String;"
#define D_INTARR  "[I"
#define D_CHARR   "[C"
#define D_BARR    "[B"
#define D_OBJARR  "[Ljava/lang/Object;"
#define D_VECTOR  "Ljava/util/Vector;"
#define D_FORM    "Ljavax/microedition/lcdui/Form;"
#define D_DISPLAY "Ljavax/microedition/lcdui/Displayable;"
#define D_DISPLAYS "Ljavax/microedition/lcdui/Display;"
#define D_CL      "Ljavax/microedition/lcdui/CommandListener;"
#define D_ICL     "Ljavax/microedition/lcdui/ItemCommandListener;"
#define D_ISL     "Ljavax/microedition/lcdui/ItemStateListener;"
#define D_RUN     "Ljava/lang/Runnable;"

/*
 * Field names come straight from nj_midp.h, which is the ABI between MIDP
 * modules: an Image is { imgWidth, imgHeight, imgPixels, imgMutable } and the
 * game package looks the very same names up.
 */
/*
 * javax.microedition.lcdui.Choice modes, shared by ChoiceGroup and List.
 * EXCLUSIVE and MULTIPLE are deliberately in MIDP's order, not the intuitive
 * one - mixing them up silently turns radio buttons into check boxes.
 */
#define NJ_CHOICE_EXCLUSIVE 1
#define NJ_CHOICE_MULTIPLE  2
#define NJ_CHOICE_IMPLICIT  3
#define NJ_CHOICE_POPUP     4  /* MIDP 2.0 Choice.POPUP: ChoiceGroup only */

#define F_IMG_W    NJ_F_IMG_WIDTH
#define F_IMG_H    NJ_F_IMG_HEIGHT
#define F_IMG_PX   NJ_F_IMG_PIXELS
#define F_IMG_MUT  NJ_F_IMG_MUTABLE

#define F_G_TGT    NJ_F_G_TARGET
#define F_G_TX     NJ_F_G_TX
#define F_G_TY     NJ_F_G_TY
#define F_G_CX     NJ_F_G_CX
#define F_G_CY     NJ_F_G_CY
#define F_G_CW     NJ_F_G_CW
#define F_G_CH     NJ_F_G_CH
#define F_G_COLOR  NJ_F_G_COLOR
#define F_G_BLEND  NJ_F_G_BLEND
#define F_G_STROKE NJ_F_G_STROKE
#define F_G_FONT   NJ_F_G_FONT
#define F_G_XOR    NJ_F_G_XOR
#define F_G_XORC   NJ_F_G_XORCOLOR

#define F_FONT_FACE  NJ_F_FONT_FACE
#define F_FONT_STYLE NJ_F_FONT_STYLE
#define F_FONT_SIZE  NJ_F_FONT_SIZE

#define F_D_TITLE    NJ_F_D_TITLE
#define F_D_TICKER   NJ_F_D_TICKER
#define F_D_LISTENER NJ_F_D_LISTENER
#define F_D_COMMANDS NJ_F_D_COMMANDS
#define F_D_FULL     NJ_F_D_FULLSCRN
#define F_D_KEYCHAR  NJ_F_D_KEYCHAR

#define F_C_BUFFER   NJ_F_C_BUFFER
#define F_C_WIDTH    NJ_F_C_WIDTH
#define F_C_HEIGHT   NJ_F_C_HEIGHT
#define F_C_KEYS     NJ_F_C_KEYS
#define F_C_VISIBLE  NJ_F_C_VISIBLE
#define F_C_PRESSED  NJ_F_C_PRESSED
#define F_C_SIZEW    NJ_F_C_SIZEW
#define F_C_SIZEH    NJ_F_C_SIZEH

#define F_GC_SUPPRESS NJ_F_GC_SUPPRESS
#define F_GC_FULL     NJ_F_GC_FULL

#define F_DISP_CUR   NJ_F_DISP_CUR
#define F_DISP_ALERT NJ_F_DISP_ALERT

#define F_AL_TIMEOUT NJ_F_AL_TIMEOUT
#define F_AL_TYPE    NJ_F_AL_TYPE
#define F_AL_STRING  NJ_F_AL_STRING
#define F_AL_IMAGE   NJ_F_AL_IMAGE
#define F_AL_INDEF   NJ_F_AL_INDEF

/* Defined with the Display natives, used by the frame hook above them. */

/* Defined with the Alert natives, called from every frame boundary: the
 * frame-pump equivalent of the reference Alert timeout thread. */
static void alert_frame_check(nj_vm *vm);

/* ------------------------------------------------------------------ */
/* Small field helpers                                                 */
/* ------------------------------------------------------------------ */
static nj_field *fld(nj_vm *vm, const char *cls, const char *name,
                     const char *desc, int is_static)
{
    return nj_field_lookup(vm, cls, name, desc, is_static);
}

static nj_s4 fget(nj_vm *vm, nj_ref o, const char *cls, const char *name,
                  const char *desc)
{
    nj_field *f = fld(vm, cls, name, desc, 0);
    return f ? nj_field_read_int(vm, o, f) : 0;
}

/* fget() for the fields the text path reads on every line: the field pointer
 * is resolved once per VM instead of once per call. */
static nj_s4 fget_hot(nj_vm *vm, nj_ref o, int slot, const char *cls,
                      const char *name, const char *desc)
{
    nj_field *f;
    (void)slot; /* only used by the memo build */
    f = nj_hot_field(vm, slot, cls, name, desc);
    return f ? nj_field_read_int(vm, o, f) : 0;
}

static void fput(nj_vm *vm, nj_ref o, const char *cls, const char *name,
                 const char *desc, nj_s4 v)
{
    nj_field *f = fld(vm, cls, name, desc, 0);
    if (f) {
        nj_field_write_int(vm, o, f, v);
    }
}

static nj_ref rget(nj_vm *vm, nj_ref o, const char *cls, const char *name,
                   const char *desc)
{
    nj_field *f = fld(vm, cls, name, desc, 0);
    return f ? nj_field_read_ref(vm, o, f) : NULL;
}

static nj_ref rget_hot(nj_vm *vm, nj_ref o, int slot, const char *cls,
                       const char *name, const char *desc)
{
    nj_field *f;
    (void)slot; /* only used by the memo build */
    f = nj_hot_field(vm, slot, cls, name, desc);
    return f ? nj_field_read_ref(vm, o, f) : NULL;
}

static void rput(nj_vm *vm, nj_ref o, const char *cls, const char *name,
                 const char *desc, nj_ref v)
{
    nj_field *f = fld(vm, cls, name, desc, 0);
    if (f) {
        nj_field_write_ref(vm, o, f, v);
    }
}

static nj_ref rgets(nj_vm *vm, const char *cls, const char *name,
                    const char *desc)
{
    nj_field *f = fld(vm, cls, name, desc, 1);
    return f ? nj_field_read_ref(vm, NULL, f) : NULL;
}

static void rputs(nj_vm *vm, const char *cls, const char *name,
                  const char *desc, nj_ref v)
{
    nj_field *f = fld(vm, cls, name, desc, 1);
    if (f) {
        nj_field_write_ref(vm, NULL, f, v);
    }
}

static nj_s4 sget(nj_vm *vm, const char *cls, const char *name,
                   const char *desc)
{
    nj_field *f = fld(vm, cls, name, desc, 1);
    return f ? nj_field_read_int(vm, NULL, f) : 0;
}

static void sput(nj_vm *vm, const char *cls, const char *name,
                  const char *desc, nj_s4 v)
{
    nj_field *f = fld(vm, cls, name, desc, 1);
    if (f) {
        nj_field_write_int(vm, NULL, f, v);
    }
}

/* A NULL object from nj_object_new() already carries either
 * NoClassDefFoundError(<class>) or OutOfMemoryError.  Only add the OOM when the
 * call failed silently, so a failed MIDlet start always names the class that
 * could not be loaded rather than reporting a bare error. */
static nj_status new_failed(nj_vm *vm)
{
    return vm->exception ? NJ_ERR : nj_throw_oom(vm);
}

/* Is `o` an instance of `cls` (i.e. would `o instanceof cls` be true)? */
static int isa(nj_vm *vm, nj_ref o, const char *cls)
{
    nj_class *c;

    if (!o || !o->cls) {
        return 0;
    }
    c = nj_class_lookup(vm, cls);
    return c ? nj_class_is_subclass_of(o->cls, c) : 0;
}

/* Public wrapper used by other libraries (Nokia CanvasItem parent checks). */
int nj_midp_is_canvas(nj_vm *vm, nj_ref o)
{
    return isa(vm, o, NJ_C_CANVAS);
}

/* ------------------------------------------------------------------ */
/* Image                                                               */
/* ------------------------------------------------------------------ */
/* An Image is { imgWidth, imgHeight, imgPixels ([I, ARGB8888), imgMutable }. */

static int img_dims(nj_vm *vm, nj_ref img, int *w, int *h)
{
    nj_field *fw, *fh;

    if (!img) {
        return 0;
    }
    /* These three fields are read for every Image on the blit path (the
     * renderer asks for the same Image dozens of times per draw), so resolve
     * them once per VM instead of hashing class/member/descriptor triples. */
    fw = nj_hot_field(vm, NJ_HF_IMG_W, NJ_C_IMAGE, F_IMG_W, D_INT);
    fh = nj_hot_field(vm, NJ_HF_IMG_H, NJ_C_IMAGE, F_IMG_H, D_INT);
    if (!fw || !fh) {
        return 0;
    }
    if (w) { *w = nj_field_read_int(vm, img, fw); }
    if (h) { *h = nj_field_read_int(vm, img, fh); }
    return 1;
}

/* Allocate a transparent-black Image of w x h, or NULL with an exception. */
/*
 * True when w*h pixels fit in a Java int[] length, which is what the
 * Image's pixel array has to be.  Without this check the pixel count is
 * computed in 32-bit arithmetic and wraps: Image.createImage(65536, 65536)
 * asked for a zero-length array and then the white-fill loop wrote 2^32
 * pixels past it.  A count that cannot be represented is an allocation the
 * device cannot satisfy, so it is an OutOfMemoryError, not an IAE.
 */
static int img_pixels_fit(int w, int h)
{
    return w > 0 && h > 0 &&
           (nj_u8)(nj_u4)w * (nj_u8)(nj_u4)h <= 0x7FFFFFFFu;
}

static nj_ref img_alloc(nj_vm *vm, int w, int h, int mutable)
{
    nj_ref img;
    nj_ref px;
    nj_field *fw, *fh, *fp, *fm;
    nj_u4 mark;

    if (!vm) {
        return NULL;
    }
    if (w <= 0 || h <= 0) {
        (void)nj_throw(vm, "java/lang/IllegalArgumentException",
                       "image dimensions must be positive");
        return NULL;
    }
    if (!img_pixels_fit(w, h)) {
        (void)nj_throw_oom(vm);
        return NULL;
    }
    fw = fld(vm, NJ_C_IMAGE, F_IMG_W, D_INT, 0);
    fh = fld(vm, NJ_C_IMAGE, F_IMG_H, D_INT, 0);
    fp = fld(vm, NJ_C_IMAGE, F_IMG_PX, D_INTARR, 0);
    fm = fld(vm, NJ_C_IMAGE, F_IMG_MUT, D_BOOL, 0);
    if (!fw || !fh || !fp || !fm) {
        (void)nj_throw(vm, "java/lang/InternalError", "Image layout");
        return NULL;
    }
    /*
     * The pixel array is w*h ints: a 295x279 Image asks for 329 KB, which is
     * enough that allocating it runs a collection.  The half-built Image
     * exists only in this C local until it is returned, so it has to be
     * rooted across that call - otherwise the sweep frees it and writes a
     * free-list link over its first word, and the caller gets a dangling
     * Image whose `cls` is not an nj_class at all.  The symptom is nowhere
     * near here: storing that Image into an Image[] throws
     * ArrayStoreException (the assignability test dereferences the bogus
     * cls), and a game that catches its own loader failure then paints a
     * null Image every frame - 火影忍者-终极格斗_6604 lost its first frame
     * that way, at e.paint+376.
     */
    mark = nj_root_mark(vm);
    img = nj_object_new(vm, NJ_C_IMAGE);
    if (!img) {
        nj_root_release(vm, mark);
        return NULL;
    }
    img = nj_root(vm, img);
    if (nj_root_mark(vm) != mark + 1u) {
        nj_root_release(vm, mark);
        (void)nj_throw_oom(vm);
        return NULL;
    }
    px = nj_int_array_new(vm, (nj_u4)w * (nj_u4)h);
    if (!px) {
        nj_root_release(vm, mark);
        return NULL;
    }
    px = nj_root(vm, px);
    if (nj_root_mark(vm) != mark + 2u) {
        nj_root_release(vm, mark);
        (void)nj_throw_oom(vm);
        return NULL;
    }
    if (mutable) {
        /*
         * MIDP 2.0, Image.createImage(int width, int height): "Every pixel
         * within the newly created image is white", and of the class: "Every
         * pixel within a mutable image is always fully opaque."  A Java int[]
         * arrives zeroed, which is transparent BLACK.  A title builds its
         * scenery in one of these: it draws a background into part of it,
         * blends sprites over it, then blits it - and against black the
         * sprites come out dark while the pixels it never touched see through
         * to whatever is behind the image.  合金弹头2013BT版_678 re-blends
         * into the same buffer every frame, so that read as scenery that
         * flickers between the two.
         */
        nj_u4 *mp = (nj_u4 *)px->u.bytes;
        nj_size n = (nj_size)w * (nj_size)h, k;
        for (k = 0; k < n; k++) {
            mp[k] = 0xFFFFFFFFu;
        }
    }
    nj_field_write_int(vm, img, fw, w);
    nj_field_write_int(vm, img, fh, h);
    nj_field_write_int(vm, img, fm, mutable ? 1 : 0);
    nj_field_write_ref(vm, img, fp, px);
    nj_root_release(vm, mark);
    return img;
}

/* Build a stack nj_image view over an Image for the blitters. */
int nj_midp_image_view(nj_vm *vm, nj_ref img, nj_image *out)
{
    int w = 0, h = 0;
    nj_u4 *px;

    if (!img || !img_dims(vm, img, &w, &h) || w <= 0 || h <= 0) {
        return 0;
    }
    px = nj_midp_image_pixels(vm, img);
    if (!px) {
        return 0;
    }
    out->width = w;
    out->height = h;
    out->format = NJ_PIXFMT_ARGB8888;
    out->pixels = px;
    /* NOT measured.  The rasteriser decides per pixel whether to copy or to
       blend, so the only thing a pre-scan buys is the scan itself - and for a
       full-screen image that is 76,800 reads per blit, every frame (23% of the
       sampled time in a 1200-frame run of 合金弹头4(完美汉化版)_4053, whose
       whole screen is one opaque image).  Nothing reads this field. */
    out->has_alpha = 0;
    return 1;
}

nj_ref nj_midp_image_new(nj_vm *vm, int w, int h, int mutable)
{
    return img_alloc(vm, w, h, mutable);
}

nj_ref nj_midp_image_adopt(nj_vm *vm, nj_u4 *pixels, int w, int h)
{
    nj_ref img;
    nj_ref px;
    nj_field *fp;

    if (!vm || !pixels || w <= 0 || h <= 0) {
        return NULL;
    }
    img = img_alloc(vm, w, h, 0);
    if (!img) {
        return NULL;
    }
    fp = fld(vm, NJ_C_IMAGE, F_IMG_PX, D_INTARR, 0);
    px = fp ? nj_field_read_ref(vm, img, fp) : NULL;
    if (!px) {
        return NULL;
    }
    memcpy(px->u.bytes, pixels, (nj_size)w * (nj_size)h * sizeof(nj_u4));
    return img;
}

int nj_midp_image_size(nj_vm *vm, nj_ref image_obj, int *w, int *h)
{
    int rw = 0, rh = 0;

    if (!img_dims(vm, image_obj, &rw, &rh)) {
        return 0;
    }
    if (w) { *w = rw; }
    if (h) { *h = rh; }
    return 1;
}

nj_u4 *nj_midp_image_pixels(nj_vm *vm, nj_ref image_obj)
{
    nj_field *fp;
    nj_ref px;

    if (!image_obj) {
        return NULL;
    }
    fp = nj_hot_field(vm, NJ_HF_IMG_PX, NJ_C_IMAGE, F_IMG_PX, D_INTARR);
    px = fp ? nj_field_read_ref(vm, image_obj, fp) : NULL;
    if (!px || px->kind != NJ_OBJ_ARRAY || px->aflags != NJ_ARRAY_T_INT) {
        return NULL;
    }
    return (nj_u4 *)px->u.bytes;
}

/*
 * Expose an Image's Java int[] as an nj_surface without copying: the
 * rasterizer writes straight into the Java heap, which is what makes
 * double-buffered MIDlets cheap.  Images are always ARGB8888 internally.
 */
nj_surface *nj_midp_surface(nj_vm *vm, nj_ref image_obj, nj_surface *scratch)
{
    nj_u4 *px;
    int w = 0, h = 0;

    if (!vm || !scratch) {
        return NULL;
    }
    if (!image_obj) {
        return nj_midp_screen(vm);
    }
    if (!img_dims(vm, image_obj, &w, &h)) {
        (void)nj_throw(vm, "java/lang/NullPointerException", "image is null");
        return NULL;
    }
    px = nj_midp_image_pixels(vm, image_obj);
    if (!px) {
        (void)nj_throw(vm, "java/lang/IllegalStateException",
                       "image has no pixel store");
        return NULL;
    }
    scratch->pixels = px;
    scratch->width = w;
    scratch->height = h;
    scratch->stride = w * 4;
    scratch->format = NJ_PIXFMT_ARGB8888;
    scratch->bpp = 4;
    return scratch;
}

/* ================================================================== */
/* The framebuffer                                                     */
/* ================================================================== */
/*
 * The screen buffer belongs to the VM (host allocation) so that
 * nj_vm_destroy() releases it, and vm->screen views it.  nj_midp_screen()
 * creates it lazily: nothing is allocated during nj_vm_create() that a MIDlet
 * without a user interface would have to pay for.
 */
nj_surface *nj_midp_screen(nj_vm *vm)
{
    int w, h, fmt = NJ_PIXFMT;
    nj_u1 *buf;
    int bpp;

    if (!vm) {
        return NULL;
    }
    /*
     * Already up?  Ask the SURFACE, not the ownership flag.
     *
     * The original guard was `screen_pixels && screen.pixels == screen_pixels`,
     * which is only true when the runtime allocated the buffer itself.  With a
     * port-owned framebuffer screen_pixels is NULL, so the guard never fired:
     * the second caller fell through, skipped the w<=0 block (screen_w was now
     * set), and allocated a fresh private buffer over the top.  The first
     * caller got the port's memory and everyone after got a private copy, so
     * the runtime rendered into one buffer while the port presented the other -
     * a permanently black screen with no error anywhere.
     */
    if (vm->screen.pixels && vm->screen_w > 0 && vm->screen_h > 0) {
        return &vm->screen;
    }
    w = (int)vm->screen_w;
    h = (int)vm->screen_h;
    if (w <= 0 || h <= 0) {
        int pw = 0, ph = 0, pstride = 0;
        void *ppixels = NULL;
        if (vm->port && vm->port->display_init) {
            int pf = vm->port->display_init(vm->port->ud, &pw, &ph, &pstride,
                                            &ppixels);
            if (pf >= 0) {
                fmt = pf;
            }
        }
        w = (pw > 0) ? pw : NJ_SCREEN_WIDTH;
        h = (ph > 0) ? ph : NJ_SCREEN_HEIGHT;

        /*
         * USE THE PORT'S BUFFER.
         *
         * display_init() is not a way to ask for the screen size - it is how a
         * port publishes the framebuffer it wants drawn into, and the port
         * presents from exactly that memory (the headless port writes its PPM
         * frames from it, an ESP32 DMAs it to the panel, an Android port copies
         * it into the window).
         *
         * Allocating a second, private buffer here looks harmless and is the
         * worst possible failure: the runtime renders correctly into one
         * buffer, the port faithfully presents the other, and the screen is
         * black forever with no error anywhere.  It survived a long time
         * because every unit test reads the framebuffer through this function
         * rather than through the port.
         *
         * The port owns this memory and releases it in its shutdown hook, so
         * screen_pixels stays NULL to mark it as "not ours to free".
         */
        if (ppixels && pstride > 0) {
            int bpp0 = (fmt == NJ_PIXFMT_ARGB8888) ? 4
                       : ((fmt == NJ_PIXFMT_RGB888) ? 3 : 2);
            vm->screen_pixels = NULL;
            vm->screen.pixels = ppixels;
            vm->screen.width = w;
            vm->screen.height = h;
            vm->screen.stride = pstride;
            vm->screen.format = fmt;
            vm->screen.bpp = bpp0;
            vm->screen_w = (nj_u2)w;
            vm->screen_h = (nj_u2)h;
            goto screen_ready;
        }
    }
    if (vm->port) {
        if (vm->port->width > 0)  { w = vm->port->width; }
        if (vm->port->height > 0) { h = vm->port->height; }
    }
    bpp = (fmt == NJ_PIXFMT_ARGB8888) ? 4 : ((fmt == NJ_PIXFMT_RGB888) ? 3 : 2);
    buf = (nj_u1 *)nj_host_alloc(vm, (nj_size)w * (nj_size)h * (nj_size)bpp);
    if (!buf) {
        return NULL;
    }
    vm->screen_pixels = buf;
    vm->screen.pixels = buf;
    vm->screen.width = w;
    vm->screen.height = h;
    vm->screen.stride = w * bpp;
    vm->screen.format = fmt;
    vm->screen.bpp = bpp;
    vm->screen_w = (nj_u2)w;
    vm->screen_h = (nj_u2)h;

screen_ready:
    /*
     * What can this device do?  Ports describe themselves through the port
     * struct and the pixel format; Canvas.hasPointerEvents() and friends read
     * the answer back from these bits.
     */
    vm->midp_flags = 0u;
    if (vm->port && vm->port->input_poll) {
        vm->midp_flags |= NJ_MIDP_HAS_POINTER;
    }
    vm->midp_flags |= NJ_MIDP_HAS_SOFTKEYS;
    if (fmt == NJ_PIXFMT_ARGB8888) {
        vm->midp_flags |= NJ_MIDP_SUPPORTS_ALPHA;
    }
    if (!vm->fonts.initialized) {
        nj_fontset_init(&vm->fonts);
    }
    return &vm->screen;
}

void nj_midp_repaint(nj_vm *vm)
{
    if (vm) {
        vm->repaint_pending = NJ_MIDP_REPAINT_FRESH;
    }
}

/*
 * A full-screen, opaque Canvas at an integer render scale already holds the
 * finished frame in its own physical companion: every draw in paint() was
 * expanded into it as it happened.  Expanding that same logical image into
 * the screen's companion a second time is what it costs to copy the frame at
 * 8x - measured at 6.8 ms of a 9.2 ms frame for a full-screen 2D title - and
 * it cannot change a pixel, because at an integer scale the nearest-sample
 * expansion of a composite equals the composite of the expansions, and the
 * canvas is opaque, so nothing under it can show through.
 *
 * Anything that makes the two pictures differ opts out: a canvas that does
 * not cover the screen, a translucent canvas (the present blit would blend
 * it over the screen's pixels), asset filtering (the filter is applied per
 * draw, not to the composite), SSAA (the screen companion is the supersampled
 * one that gets resolved), direct video (drawn over the canvas afterwards)
 * and a port without display_hd.  The old path also remains the fallback if
 * the canvas turns out to have no companion at the frame's scale.
 */
static int present_canvas_opaque(const nj_image *view)
{
    int y, x;

    if (view->format != NJ_PIXFMT_ARGB8888) {
        return 1;
    }
    for (y = 0; y < view->height; ++y) {
        const nj_u4 *row = view->pixels +
                            (nj_size)y * (nj_size)view->width;
        for (x = 0; x < view->width; x += 8) {
            int n = view->width - x;
            if (n >= 8) {
                nj_u4 a = (row[x] & 0xff000000u) & (row[x + 1] & 0xff000000u) &
                          (row[x + 2] & 0xff000000u) & (row[x + 3] & 0xff000000u);
                nj_u4 b = (row[x + 4] & 0xff000000u) & (row[x + 5] & 0xff000000u) &
                          (row[x + 6] & 0xff000000u) & (row[x + 7] & 0xff000000u);
                if ((a & b) != 0xff000000u) {
                    return 0;
                }
            } else {
                int i;
                for (i = 0; i < n; ++i) {
                    if ((row[x + i] & 0xff000000u) != 0xff000000u) {
                        return 0;
                    }
                }
            }
        }
    }
    return 1;
}

static int present_canvas_direct(nj_vm *vm, const nj_surface *scr,
                                 const nj_image *view)
{
#if !NJ_PRESENT_CANVAS_DIRECT
    (void)vm; (void)scr; (void)view;
    return 0;
#else
    if (!vm->port || !vm->port->display_hd) {
        return 0;
    }
    if (vm->render_quality.scale < 2 || vm->render_quality.ssaa != 1) {
        return 0;
    }
    if (vm->render_quality.smooth_assets != NJ_ASSET_NEAREST) {
        return 0;
    }
    if (view->width != scr->width || view->height != scr->height) {
        return 0;
    }
    return present_canvas_opaque(view);
#endif
}

void nj_midp_present(nj_vm *vm)
{
    int video_active;
    int direct = 0;
    nj_image direct_view;

    if (!vm) {
        return;
    }
    /* Publish every deferred 3D batch before the frame is read. */
    nj_m3g_flush_why(vm, NJ_M3G_FLUSH_PRESENT);
    /* Safety net for frames the runner did not paint itself: the Alert
     * timeout still fires at the frame boundary. */
    alert_frame_check(vm);
    /* Queried before the canvas blit: a presented Canvas must not take the
     * direct path while a video overlay is drawn over it afterwards. */
    video_active = nj_media_video_overlay(vm);
    {
        /*
         * Mirror the current Canvas' buffer onto the screen HERE, at the frame
         * boundary, rather than at the end of nj_midp_paint().  A title may
         * keep the Graphics that paint() handed it and go on drawing with it
         * after returning; a blit taken at the end of paint() can never show
         * that drawing, and the pixels it wrote are then overwritten by the
         * next paint.  合金弹头2013BT版_678 loses its foreground scenery layer
         * on alternate frames for exactly that reason.
         *
         * canvas_ensure_buffer() is deliberately not called: a present must not
         * change the canvas' geometry, it only shows what is already there.
         */
        nj_ref cur = nj_midp_current(vm);

        if (cur && isa(vm, cur, NJ_C_CANVAS) && !isa(vm, cur, NJ_C_GAMECANVAS)
            && vm->screen.pixels) {
            nj_surface *scr = nj_midp_screen(vm);
            nj_ref buf = rget(vm, cur, NJ_C_CANVAS, F_C_BUFFER, D_IMAGE);
            nj_image view;

            if (scr && buf && nj_midp_image_view(vm, buf, &view)) {
                nj_gfx blit;
                direct = !video_active && present_canvas_direct(vm, scr, &view);
                nj_midp_gfx_init(vm, &blit, scr);
                if (direct) {
                    /* Only the logical screen; the physical frame is the
                       canvas' own companion, presented below. */
                    direct_view = view;
                    blit.mirror = NULL;
                }
                nj_gfx_draw_image(&blit, &view, 0, 0, 0, 0, view.width,
                                  view.height);
            }
        }
    }
    /*
     * Direct video (MMAPI VideoControl, USE_DIRECT_VIDEO): the movie is not
     * part of the Canvas' own paint(); it is drawn over the display after the
     * Canvas content and before the port presents, which is where a handset's
     * video overlay also sits.  A no-op unless a started video Player asked
     * for it and this displayable is the Canvas it registered.
     */
    /* A producer-owned GameCanvas cannot change the committed screen between
     * flushes. Keep input/audio/frame pacing and the host HUD ticking, without
     * making the port compare the same large framebuffer on every VM slice.
     * Ordinary Canvas and legacy GameCanvas still require their old presents;
     * direct video also bypasses this optimization. Ports opt in explicitly. */
    if (vm->port && vm->port->display_idle && !video_active &&
        !vm->painted_in_frame && (vm->app_painted & 2u)) {
        nj_ref current = nj_midp_current(vm);
        if (current && isa(vm, current, NJ_C_GAMECANVAS)) {
            vm->port->display_idle(vm->port->ud);
            return;
        }
    }
    if (vm->render_quality.scale > 1 || vm->render_quality.ssaa > 1) {
        if (direct && nj_midp_hd_present_image(vm, &direct_view)) {
            return;
        }
        if (direct) {
            /* The canvas had no companion at the frame's scale after all (a
               quality change or a failed resident sync): expand it now. */
            nj_surface *scr = nj_midp_screen(vm);
            nj_gfx blit;
            nj_midp_gfx_init(vm, &blit, scr);
            nj_gfx_draw_image(&blit, &direct_view, 0, 0, 0, 0,
                              direct_view.width, direct_view.height);
        }
        if (nj_midp_hd_present(vm)) {
            return;
        }
    }
    if (vm->port && vm->port->display_present && vm->screen.pixels) {
        vm->port->display_present(vm->port->ud, 0, 0, vm->screen.width,
                                  vm->screen.height);
    }
}

nj_fontset *nj_midp_fonts(nj_vm *vm)
{
    if (!vm) {
        return NULL;
    }
    if (!vm->fonts.initialized) {
        nj_fontset_init(&vm->fonts);
    }
    return &vm->fonts;
}

const nj_font *nj_midp_font_for(nj_vm *vm, nj_ref font_obj)
{
    int style, size;

    if (!vm) {
        return NULL;
    }
    if (!vm->fonts.initialized) {
        nj_fontset_init(&vm->fonts);
    }
    if (!font_obj) {
        return nj_fontset_get(&vm->fonts, NJ_FONT_SIZE_MEDIUM,
                              NJ_FONT_STYLE_PLAIN);
    }
    style = (int)fget_hot(vm, font_obj, NJ_HF_FONT_STYLE, NJ_C_FONT,
                          F_FONT_STYLE, D_INT);
    size = (int)fget_hot(vm, font_obj, NJ_HF_FONT_SIZE, NJ_C_FONT,
                         F_FONT_SIZE, D_INT);
    return nj_fontset_get(&vm->fonts, size, style);
}

/* ================================================================== */
/* Graphics                                                            */
/* ================================================================== */
/*
 * A Java Graphics is the *serialised* form of an nj_gfx.  Every native below
 * follows the same three steps:
 *
 *   1. nj_gfx_load()  : build an nj_gfx on the C stack from the Java fields
 *   2. call exactly one nj_gfx_* primitive
 *   3. nj_gfx_store() : write the mutated fields back
 *
 * Nothing is cached between calls because the Java object is the single source
 * of truth: it survives a GC (which may move nothing today but is allowed to),
 * it can be handed to another thread, and it needs no teardown.
 */
#define G_CLS NJ_C_GRAPHICS

static const nj_font *gfx_font_of(nj_vm *vm, nj_ref g_obj)
{
    nj_ref fo = rget_hot(vm, g_obj, NJ_HF_G_FONT, G_CLS, F_G_FONT,
                        D_FONT);
    return nj_midp_font_for(vm, fo);
}

/*
 * Load the Java state into `g`.  `surf_scratch` must outlive the call; it
 * receives the target Image's pixels when the Graphics is bound to one.
 */
static int gfx_load(nj_vm *vm, nj_ref g_obj, nj_gfx *g, nj_surface *surf_scratch)
{
    nj_ref target;
    nj_surface *s;
    int tx, ty, cx, cy, cw, ch;

    if (!vm || !g_obj) {
        return 0;
    }
    /* A deferred Graphics3D batch may still be queued for this very surface;
     * any Graphics call can draw over it or read it back. */
#ifdef NJ_GFX_2D_STATS
    nj_gfx_2d_stats_start_interval(nj_m3g_pending(vm));
#endif
    nj_m3g_flush_why(vm, NJ_M3G_FLUSH_GFX);
    target = rget_hot(vm, g_obj, NJ_HF_G_TGT, G_CLS, F_G_TGT, D_IMAGE);
    s = nj_midp_surface(vm, target, surf_scratch);
    if (!s) {
        return 0;
    }
    /*
     * Every Graphics method - draw and query alike - comes through here, so
     * this is the one place a call count can be taken without touching the
     * pixel path.  A frame that was painted but is empty shows up as
     * paints rising while this does not.
     */
    vm->gfx_calls++;
    nj_midp_gfx_init(vm, g, s);
    if (vm->port) {
        g->fill_rect = vm->port->gfx_fill_rect;
        g->fill_ud = vm->port->ud;
    }

    tx = (int)fget_hot(vm, g_obj, NJ_HF_G_TX, G_CLS, F_G_TX, D_INT);
    ty = (int)fget_hot(vm, g_obj, NJ_HF_G_TY, G_CLS, F_G_TY, D_INT);
    g->translate_x = tx;
    g->translate_y = ty;

    cx = (int)fget_hot(vm, g_obj, NJ_HF_G_CX, G_CLS, F_G_CX, D_INT);
    cy = (int)fget_hot(vm, g_obj, NJ_HF_G_CY, G_CLS, F_G_CY, D_INT);
    cw = (int)fget_hot(vm, g_obj, NJ_HF_G_CW, G_CLS, F_G_CW, D_INT);
    ch = (int)fget_hot(vm, g_obj, NJ_HF_G_CH, G_CLS, F_G_CH, D_INT);
    /*
     * No fallback here on purpose.  A non-positive size is an EMPTY clip, which
     * is what setClip() asked for, and gfx_new() has already written the whole
     * target into these fields for a Graphics nobody has clipped yet - so the
     * two cases are told apart at construction instead of being guessed at on
     * every load.  Reinstating a "cw <= 0 means the whole surface" fallback
     * here reintroduces the bug that tests/test_clip.c exists for.
     */
    /*
     * The clip fields (NJ_F_G_CX/CY/CW/CH) hold USER-space coordinates, exactly
     * like Graphics.getClipX(), and nj_gfx_set_clip() applies the translate
     * itself - so the stored values are passed through unchanged.  Adding the
     * translate here would count it twice and the clip would drift by (tx,ty)
     * between setClip() and every following draw.
     */
    nj_gfx_set_clip(g, cx, cy, cw, ch);

    nj_gfx_set_color(g, (nj_u4)fget_hot(vm, g_obj, NJ_HF_G_COLOR, G_CLS, F_G_COLOR, D_INT));
    g->blend = (int)fget_hot(vm, g_obj, NJ_HF_G_BLEND, G_CLS, F_G_BLEND, D_INT);
    g->stroke = (int)fget_hot(vm, g_obj, NJ_HF_G_STROKE, G_CLS, F_G_STROKE, D_INT);
    g->font = gfx_font_of(vm, g_obj);
    if (fget_hot(vm, g_obj, NJ_HF_G_XOR, G_CLS, F_G_XOR, D_INT) != 0) {
        g->use_xor = 1;
        g->xor_color = (nj_u4)fget_hot(vm, g_obj, NJ_HF_G_XORC, G_CLS, F_G_XORC, D_INT);
    }
    return 1;
}

/* Write the mutated nj_gfx state back into the Java object. */
static void gfx_store(nj_vm *vm, nj_ref g_obj, const nj_gfx *g)
{
    nj_field *f;

    if (!vm || !g_obj || !g) {
        return;
    }
    f = nj_hot_field(vm, NJ_HF_G_TX, G_CLS, F_G_TX, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->translate_x); }
    f = nj_hot_field(vm, NJ_HF_G_TY, G_CLS, F_G_TY, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->translate_y); }
    /* The clip is kept in *user* space, so getClipX() reports what the caller
     * set even after a translate(). */
    f = nj_hot_field(vm, NJ_HF_G_CX, G_CLS, F_G_CX, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->clip_x - g->translate_x); }
    f = nj_hot_field(vm, NJ_HF_G_CY, G_CLS, F_G_CY, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->clip_y - g->translate_y); }
    f = nj_hot_field(vm, NJ_HF_G_CW, G_CLS, F_G_CW, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->clip_w); }
    f = nj_hot_field(vm, NJ_HF_G_CH, G_CLS, F_G_CH, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->clip_h); }
    f = nj_hot_field(vm, NJ_HF_G_COLOR, G_CLS, F_G_COLOR, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, (nj_s4)g->color); }
    f = nj_hot_field(vm, NJ_HF_G_BLEND, G_CLS, F_G_BLEND, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->blend); }
    f = nj_hot_field(vm, NJ_HF_G_STROKE, G_CLS, F_G_STROKE, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->stroke); }
    f = nj_hot_field(vm, NJ_HF_G_XOR, G_CLS, F_G_XOR, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, g->use_xor ? 1 : 0); }
    f = nj_hot_field(vm, NJ_HF_G_XORC, G_CLS, F_G_XORC, D_INT);
    if (f) { nj_field_write_int(vm, g_obj, f, (nj_s4)g->xor_color); }
}

/*
 * See nj_midp.h.  The colour is forced opaque for the same reason
 * Graphics.setColor(int) does it: a triangle with alpha 0 would be invisible
 * and the caller would have no way to tell that from a projection that put it
 * off screen.
 */
int nj_midp_gfx_triangle(nj_vm *vm, nj_ref g_obj,
                         nj_s4 x1, nj_s4 y1, nj_s4 x2, nj_s4 y2,
                         nj_s4 x3, nj_s4 y3, nj_u4 argb)
{
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, g_obj, &g, &sc)) {
        return 0;
    }
    nj_gfx_set_color(&g, argb | 0xFF000000u);
    nj_gfx_triangle(&g, x1, y1, x2, y2, x3, y3, 1);
    gfx_store(vm, g_obj, &g);
    return 1;
}

/*
 * Read-only batch variant: fill an nj_gfx from the bound Graphics once, so a
 * bulk renderer can draw many primitives without the per-primitive field
 * traffic and without writing anything back (the caller's Graphics must keep
 * its colour/translate/clip).  See nj_midp.h.
 */
int nj_midp_gfx_load(nj_vm *vm, nj_ref g_obj, nj_gfx *g, nj_surface *scratch)
{
    if (!g || !scratch) {
        return 0;
    }
    return gfx_load(vm, g_obj, g, scratch);
}


/* ---- construction ---- */
/*
 * Point `g` at `target` and put every field back to the value the constructor
 * leaves, which is what makes reusing one Graphics across paints safe: paint()
 * is allowed to change the colour, clip, blend mode or translation and expect
 * the next call to start from the defaults, exactly as a fresh object would.
 */
static nj_status gfx_reset(nj_vm *vm, nj_ref g, nj_ref target)
{
    int w = 0, h = 0;
    nj_surface *s;

    rput(vm, g, G_CLS, F_G_TGT, D_IMAGE, target);
    s = nj_midp_surface(vm, target, &(nj_surface){0});
    if (!s) {
        return NJ_ERR;
    }
    w = s->width;
    h = s->height;
    fput(vm, g, G_CLS, F_G_TX, D_INT, 0);
    fput(vm, g, G_CLS, F_G_TY, D_INT, 0);
    fput(vm, g, G_CLS, F_G_CX, D_INT, 0);
    fput(vm, g, G_CLS, F_G_CY, D_INT, 0);
    fput(vm, g, G_CLS, F_G_CW, D_INT, w);
    fput(vm, g, G_CLS, F_G_CH, D_INT, h);
    fput(vm, g, G_CLS, F_G_COLOR, D_INT, (nj_s4)0xFF000000u);
    fput(vm, g, G_CLS, F_G_BLEND, D_INT, NJ_BLEND_SRC_OVER);
    fput(vm, g, G_CLS, F_G_STROKE, D_INT, NJ_STROKE_SOLID);
    fput(vm, g, G_CLS, F_G_XOR, D_INT, 0);
    fput(vm, g, G_CLS, F_G_XORC, D_INT, 0);
    rput(vm, g, G_CLS, F_G_FONT, D_FONT, NULL);
    return NJ_OK;
}

NJFN(g_init)
{
    nj_ref self = NJ_THIS(args);
    return gfx_reset(vm, self, NJ_ARG_REF(args, 0));
}

/*
 * The no-argument constructor: a Graphics whose target is the display itself.
 * nj_gfx_load() answers with nj_midp_screen() for a null target, which is what
 * a Canvas subclass drawing outside paint() expects.
 */
NJFN(g_init_noarg)
{
    /*
     * Forward to the one-argument constructor with the receiver slot in place:
     * NJFN implementations read `this` as args[-1], so calling g_init() with a
     * one-element array made it read outside the object it was handed.  The
     * compiler only said so once the two functions were inlined together.
     */
    nj_value a[2];
    nj_value unused;
    a[0].r = NJ_THIS(args);
    a[1].r = NULL;
    unused.bits = 0u;
    return g_init(vm, th, &a[1], &unused);
}

/*
 * Build a Graphics over `target` (NULL = the display) and hand it to the
 * caller.  Used by Image.getGraphics() and by the paint machinery.
 */
/*
 * A brand new Graphics clips to its whole target.  gfx_load() reconstructs the
 * clip from the object's own fields, so those fields have to SAY so: otherwise
 * "the clip is empty" and "no clip has ever been set" are both (0,0,0,0), and
 * gfx_load() ends up guessing.  It guessed "whole target", which turned
 * setClip(x, y, 0, h) - a game clipping a strip away - into a licence to draw
 * over the entire screen.  See tests/test_clip.c.
 */
static void gfx_seed_clip(nj_vm *vm, nj_ref g, nj_ref target)
{
    nj_value args[1];
    nj_value ret;
    nj_s4 w = 0, h = 0;
    nj_field *f;

    args[0].bits = 0u;
    args[0].r = target;
    ret.bits = 0u;
    if (target && nj_call(vm, target, NJ_C_IMAGE, "getWidth", "()I", NULL, &ret)
        == NJ_OK) {
        w = ret.i;
    }
    ret.bits = 0u;
    if (target && nj_call(vm, target, NJ_C_IMAGE, "getHeight", "()I", NULL, &ret)
        == NJ_OK) {
        h = ret.i;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    f = nj_hot_field(vm, NJ_HF_G_CX, G_CLS, F_G_CX, D_INT);
    if (f) { nj_field_write_int(vm, g, f, 0); }
    f = nj_hot_field(vm, NJ_HF_G_CY, G_CLS, F_G_CY, D_INT);
    if (f) { nj_field_write_int(vm, g, f, 0); }
    f = nj_hot_field(vm, NJ_HF_G_CW, G_CLS, F_G_CW, D_INT);
    if (f) { nj_field_write_int(vm, g, f, w); }
    f = nj_hot_field(vm, NJ_HF_G_CH, G_CLS, F_G_CH, D_INT);
    if (f) { nj_field_write_int(vm, g, f, h); }
    (void)args;
}

static nj_ref gfx_new(nj_vm *vm, nj_ref target)
{
    nj_ref g;
    nj_value a1[1];

    /*
     * <init> is Java: it allocates, and the object being constructed is held
     * only by this C local, which the collector cannot see.  Without the root
     * the <init> itself could free its own receiver.  Rooting here is not
     * enough on its own - the reference has to stay rooted until paint() has
     * run, which is what canvas_call_paint_rooted() below is for.
     */
    nj_u4 mark = nj_root_mark(vm);

    g = nj_object_new(vm, G_CLS);
    if (!g) {
        nj_root_release(vm, mark);
        return NULL;
    }
    g = nj_root(vm, g);
    a1[0].r = target;
    if (nj_call_special(vm, g, G_CLS, "<init>", "(L" NJ_C_IMAGE ";)V",
                        a1, NULL) != NJ_OK) {
        nj_root_release(vm, mark);
        return NULL;
    }
    gfx_seed_clip(vm, g, target);
    nj_root_release(vm, mark);
    return g;
}

/*
 * The Graphics for one frame of Canvas.paint(), reused while it still targets
 * the same buffer.
 *
 * The frame painter used to call gfx_new() every frame, so every Canvas title
 * allocated a 160-byte javax/microedition/lcdui/Graphics per frame and threw it
 * away: a heap census on 超级马里奥_10283 showed exactly one live-but-unreachable
 * Graphics per frame (2,000 blocks after 2,000 frames, 10,000 after 10,000), and
 * the heap high-water mark grew by 160 bytes a frame on 毁灭战士3_10598,
 * 鬼泣3D中文版_3376 and 三国杀单机战功修改版_4143 too.  The reference
 * implementation hands paint() one platform graphics object instead, which is
 * also what MIDP's "the Graphics object passed to paint()" wording assumes.
 *
 * The state is reset to constructor defaults on every reuse, so a paint() that
 * moved the origin or changed the colour cannot affect the next frame.
 */
static nj_ref frame_graphics(nj_vm *vm, nj_ref buf)
{
    nj_ref g;

    if (vm->paint_graphics && vm->paint_graphics_buf == buf) {
        if (gfx_reset(vm, vm->paint_graphics, buf) != NJ_OK) {
            return NULL;
        }
        return vm->paint_graphics;
    }
    g = gfx_new(vm, buf);
    if (!g) {
        return NULL;
    }
    vm->paint_graphics = g;
    vm->paint_graphics_buf = buf;
    return g;
}

/* ---- transform ---- */
NJFN(g_translate)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_translate(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getTranslateX)
{
    ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_TX, D_INT);
    return NJ_OK;
}

NJFN(g_getTranslateY)
{
    ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_TY, D_INT);
    return NJ_OK;
}

/* ---- clipping ---- */
NJFN(g_setClip)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 x = NJ_ARG_INT(args, 0);
    nj_s4 y = NJ_ARG_INT(args, 1);
    nj_s4 w = NJ_ARG_INT(args, 2);
    nj_s4 h = NJ_ARG_INT(args, 3);
    nj_gfx g;
    nj_surface sc;

    /*
     * A negative width or height is not an error: MIDlets routinely compute
     * w = width - x with x past the edge and expect an empty clip.
     * 傲世三国志－群雄争霸_5633 and 穿越火线-韩国正版_6874 did exactly that
     * once per frame (~1600 lines between them), and the throw aborted paint().
     * nj_gfx_set_clip() already turns a non-positive size into an empty clip.
     */
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    /* User space in, user space stored: nj_gfx_set_clip() does the offset. */
    nj_gfx_set_clip(&g, (int)x, (int)y, (int)w, (int)h);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_clipRect)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_clip_rect(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                     NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getClipX) { ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_CX, D_INT); return NJ_OK; }
NJFN(g_getClipY) { ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_CY, D_INT); return NJ_OK; }
NJFN(g_getClipWidth)
{
    ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_CW, D_INT);
    return NJ_OK;
}
NJFN(g_getClipHeight)
{
    ret->i = fget(vm, NJ_THIS(args), G_CLS, F_G_CH, D_INT);
    return NJ_OK;
}

/* ---- colour ---- */
NJFN(g_setColor)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    /* MIDP defines setColor(int) as OPAQUE: only setAlpha may lower the alpha,
         * so a game writing 0x00FF0000 must still get a visible red.  Passing
         * the raw 0x00RRGGBB through leaves alpha at zero and makes every Java
         * drawing call invisible - the single most confusing possible failure,
         * because nothing errors and the screen is simply blank. */
        nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 0) | 0xFF000000u);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_setColorRGB)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 r = NJ_ARG_INT(args, 0);
    nj_s4 gg = NJ_ARG_INT(args, 1);
    nj_s4 b = NJ_ARG_INT(args, 2);
    nj_gfx g;
    nj_surface sc;

    if (r < 0 || r > 255 || gg < 0 || gg > 255 || b < 0 || b > 255) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "colour component out of range");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_set_color_rgb(&g, (int)r, (int)gg, (int)b);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getColor)
{
    ret->i = (nj_s4)((nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT) &
                     0x00FFFFFFu);
    return NJ_OK;
}

/* Graphics.getDisplayColor(int): the nearest colour the display can show for
 * the requested one.  Every pixel format this runtime has is true colour (see
 * disp_isColor), so the argument is already displayable. */
NJFN(g_getDisplayColor)
{
    ret->i = NJ_ARG_INT(args, 0);
    return NJ_OK;
}

NJFN(g_getRedComponent)
{
    ret->i = (nj_s4)(((nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT)
                      >> 16) & 0xFFu);
    return NJ_OK;
}

NJFN(g_getGreenComponent)
{
    ret->i = (nj_s4)(((nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT)
                      >> 8) & 0xFFu);
    return NJ_OK;
}

NJFN(g_getBlueComponent)
{
    ret->i = (nj_s4)((nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT)
                     & 0xFFu);
    return NJ_OK;
}

NJFN(g_getAlphaComponent)
{
    ret->i = (nj_s4)(((nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT)
                      >> 24) & 0xFFu);
    return NJ_OK;
}

NJFN(g_setAlpha)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 a = NJ_ARG_INT(args, 0);
    nj_gfx g;
    nj_surface sc;

    if (a < 0 || a > 255) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "alpha out of range");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_set_alpha(&g, (int)a);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getAlpha)
{
    /* The alpha is part of the colour field, so this needs no pixel access. */
    nj_s4 c = fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT);
    ret->i = (c >> 24) & 0xFF;
    return NJ_OK;
}

/* getGrayScale(): the luminance of the current colour. */
NJFN(g_getGrayScale)
{
    nj_u4 c = (nj_u4)fget(vm, NJ_THIS(args), G_CLS, F_G_COLOR, D_INT);
    int r = (int)((c >> 16) & 0xFFu);
    int g_ = (int)((c >> 8) & 0xFFu);
    int b = (int)(c & 0xFFu);
    ret->i = (r * 77 + g_ * 151 + b * 28) >> 8;
    return NJ_OK;
}

/* setXORMode(boolean): true starts XOR drawing against white, false stops it. */
NJFN(g_setXORModeFlag)
{
    nj_ref self = NJ_THIS(args);
    if (NJ_ARG_INT(args, 0)) {
        fput(vm, self, G_CLS, F_G_XOR, D_INT, 1);
        fput(vm, self, G_CLS, F_G_XORC, D_INT, 0x00FFFFFF);
    } else {
        fput(vm, self, G_CLS, F_G_XOR, D_INT, 0);
    }
    return NJ_OK;
}

NJFN(g_setGrayScale)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 v = NJ_ARG_INT(args, 0);
    nj_gfx g;
    nj_surface sc;

    if (v < 0 || v > 255) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "grayscale value out of range");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_set_color_rgb(&g, (int)v, (int)v, (int)v);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_setBlendMode)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 mode = NJ_ARG_INT(args, 0);
    nj_gfx g;
    nj_surface sc;

    /* MIDP 2.0: 0 = SRC_OVER, 1 = SRC. */
    if (mode != 0 && mode != 1) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown blend mode");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_set_blend(&g, (mode == 0) ? NJ_BLEND_SRC_OVER : NJ_BLEND_NONE);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getBlendMode)
{
    nj_s4 b = fget(vm, NJ_THIS(args), G_CLS, F_G_BLEND, D_INT);
    ret->i = (b == NJ_BLEND_NONE) ? 1 : 0;
    return NJ_OK;
}

NJFN(g_setStrokeStyle)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 s = NJ_ARG_INT(args, 0);
    nj_gfx g;
    nj_surface sc;

    if (s != 0 && s != 1) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown stroke style");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_set_stroke(&g, (s == 0) ? NJ_STROKE_SOLID : NJ_STROKE_DOTTED);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_getStrokeStyle)
{
    nj_s4 s = fget(vm, NJ_THIS(args), G_CLS, F_G_STROKE, D_INT);
    ret->i = (s == NJ_STROKE_DOTTED) ? 1 : 0;
    return NJ_OK;
}

NJFN(g_setFont)
{
    nj_ref self = NJ_THIS(args);
    nj_ref f = NJ_ARG_REF(args, 0);

    if (!f) {
        return nj_throw(vm, "java/lang/NullPointerException", "font is null");
    }
    rput(vm, self, G_CLS, F_G_FONT, D_FONT, f);
    return NJ_OK;
}

NJFN(g_getFont)
{
    nj_ref self = NJ_THIS(args);
    nj_ref f = rget(vm, self, G_CLS, F_G_FONT, D_FONT);

    if (!f) {
        f = rgets(vm, NJ_C_FONT, "sDefault", D_FONT);
        if (!f) {
            nj_value a1[3];
            a1[0].i = 0;
            a1[1].i = 0;
            a1[2].i = 0;
            f = nj_call_ref(vm, NULL, NJ_C_FONT, "getFont",
                            "(III)L" NJ_C_FONT ";", a1);
        }
        if (!f) {
            ret->r = NULL;
            return vm->exception ? NJ_ERR : NJ_OK;
        }
        rput(vm, self, G_CLS, F_G_FONT, D_FONT, f);
    }
    ret->r = f;
    return NJ_OK;
}

NJFN(g_setXORMode)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);
    nj_s4 argb = 0x00FFFFFF;

    if (c) {
        argb = fget(vm, c, G_CLS, F_G_COLOR, D_INT);
    }
    fput(vm, self, G_CLS, F_G_XOR, D_INT, 1);
    fput(vm, self, G_CLS, F_G_XORC, D_INT, argb);
    return NJ_OK;
}

/* ---- primitives ---- */
NJFN(g_drawLine)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_line(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawRect)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_rect(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_fillRect)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_fill_rect(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                     NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawRoundRect)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_round_rect(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                      NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
                      NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_fillRoundRect)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_fill_round_rect(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                           NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
                           NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawArc)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_arc(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
               NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
               NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_fillArc)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_fill_arc(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                    NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
                    NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawTriangle)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_triangle(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                    NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
                    NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5), 0);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_fillTriangle)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_triangle(&g, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                    NJ_ARG_INT(args, 2), NJ_ARG_INT(args, 3),
                    NJ_ARG_INT(args, 4), NJ_ARG_INT(args, 5), 1);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

/* ---- text ---- */
/*
 * javax.microedition.lcdui.Graphics' anchor constants.  These ARE the
 * renderer's NJ_ANCHOR_* bits -- the same numbers, deliberately -- because a
 * MIDlet's anchor travels from Graphics.LEFT through the native call straight
 * into nj_gfx.  The empirical proof is recorded in include/nj2me/nj_gfx.h:
 * 12476 compiled classes put TOP|LEFT (20) at the top of the anchor histogram,
 * and 20 is not even legal for text under any other reading.
 */
#define MIDP_ANCHOR_HCENTER   1
#define MIDP_ANCHOR_VCENTER   2
#define MIDP_ANCHOR_LEFT      4
#define MIDP_ANCHOR_RIGHT     8
#define MIDP_ANCHOR_TOP      16
#define MIDP_ANCHOR_BOTTOM   32
#define MIDP_ANCHOR_BASELINE 64

/*
 * The horizontal half is therefore a straight copy.  The vertical half is not,
 * because the renderer has one more case than MIDP does: its "no vertical bit
 * at all" already means BASELINE, a text blitter needing some default.  MIDP
 * instead defines a missing vertical component as TOP:
 *
 *   MIDP 2.0, Graphics, "Anchor Points":
 *   "Zero may also be used as the value of an anchor point.  Using zero
 *    for the anchor point value gives results identical to using TOP | LEFT."
 *
 * So BASELINE is the value that has to translate to *nothing*, and TOP has to
 * be spelled out explicitly.  Without that final `else`, every
 * drawString(s, x, y, 0) -- and the bare three-argument drawString, which is
 * the same call -- drew its line `ascent` pixels too high.  On the 仙剑奇侠传
 * dialogue that is a line of speech sitting on the top border of its own
 * dialogue frame.
 */
static int midp_anchor(nj_s4 anchor)
{
    int out = (int)anchor & (NJ_ANCHOR_LEFT | NJ_ANCHOR_HCENTER |
                             NJ_ANCHOR_RIGHT);

    if (anchor & MIDP_ANCHOR_TOP)           { out |= NJ_ANCHOR_TOP; }
    else if (anchor & MIDP_ANCHOR_BOTTOM)   { out |= NJ_ANCHOR_BOTTOM; }
    else if (anchor & MIDP_ANCHOR_BASELINE) { /* nothing: the blitter's default */ }
    else                                    { out |= NJ_ANCHOR_TOP; }

    return out;
}

/*
 * Images.  Same rule, but the vertical set differs: an image has no baseline,
 * so MIDP allows VCENTER (which text may not use) and forbids BASELINE (which
 * text may).  A missing vertical component still means TOP.
 */
static int midp_anchor_image(nj_s4 anchor)
{
    int out = (int)anchor & (NJ_ANCHOR_LEFT | NJ_ANCHOR_HCENTER |
                             NJ_ANCHOR_RIGHT);

    if (anchor & MIDP_ANCHOR_TOP)          { out |= NJ_ANCHOR_TOP; }
    else if (anchor & MIDP_ANCHOR_VCENTER) { out |= NJ_ANCHOR_VCENTER; }
    else if (anchor & MIDP_ANCHOR_BOTTOM)  { out |= NJ_ANCHOR_BOTTOM; }
    else                                   { out |= NJ_ANCHOR_TOP; }

    return out;
}

NJFN(g_drawString)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 x = NJ_ARG_INT(args, 1);
    nj_s4 y = NJ_ARG_INT(args, 2);
    nj_s4 anchor = NJ_ARG_INT(args, 3);
    nj_gfx g;
    nj_surface sc;

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "string is null");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_text(&g, nj_string_chars(s), (int)nj_string_len(s),
                     (int)x, (int)y, midp_anchor(anchor));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawString3)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 x = NJ_ARG_INT(args, 1);
    nj_s4 y = NJ_ARG_INT(args, 2);
    nj_gfx g;
    nj_surface sc;

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "string is null");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_text(&g, nj_string_chars(s), (int)nj_string_len(s),
                     (int)x, (int)y, NJ_ANCHOR_LEFT | NJ_ANCHOR_TOP);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawSubstring)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 x = NJ_ARG_INT(args, 3);
    nj_s4 y = NJ_ARG_INT(args, 4);
    nj_s4 anchor = NJ_ARG_INT(args, 5);
    nj_gfx g;
    nj_surface sc;

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "string is null");
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > nj_string_len(s)) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_text(&g, nj_string_chars(s) + off, (int)len, (int)x, (int)y,
                     midp_anchor(anchor));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawChars)
{
    nj_ref self = NJ_THIS(args);
    nj_ref arr = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 x = NJ_ARG_INT(args, 3);
    nj_s4 y = NJ_ARG_INT(args, 4);
    nj_s4 anchor = NJ_ARG_INT(args, 5);
    nj_gfx g;
    nj_surface sc;

    if (!arr) {
        return nj_throw(vm, "java/lang/NullPointerException", "chars is null");
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > arr->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_text(&g, (const nj_u2 *)arr->u.bytes + off, (int)len,
                     (int)x, (int)y, midp_anchor(anchor));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawChar)
{
    nj_ref self = NJ_THIS(args);
    nj_u2 ch = (nj_u2)NJ_ARG_INT(args, 0);
    nj_s4 x = NJ_ARG_INT(args, 1);
    nj_s4 y = NJ_ARG_INT(args, 2);
    nj_s4 anchor = NJ_ARG_INT(args, 3);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_text(&g, &ch, 1, (int)x, (int)y, midp_anchor(anchor));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

/* ---- images ---- */
/*
 * drawImage(Image img, int x, int y, int anchor)
 *
 * NOTE: this is NOT the same argument list as drawRegion().  drawImage blits
 * the WHOLE image with an anchor; drawRegion blits a sub-rectangle with a
 * transform and no anchor translation beyond the anchor itself.  Sharing one
 * helper between them reads past the end of the argument slots and rejects
 * perfectly ordinary calls with "negative source region".
 */
/*
 * Is this anchor illegal?  MIDP's rule is about CONFLICTS, not omissions: a
 * missing horizontal component means LEFT and a missing vertical one means
 * TOP, and 0 is a perfectly legal anchor meaning TOP|LEFT.  The old test
 * demanded a horizontal bit, so any caller that passed 0 - or Graphics.TOP on
 * its own - got "bad horizontal anchor" on every single frame and the MIDlet
 * painted nothing at all.  That is exactly how 植物大战僵尸2013完美升级版 was
 * failing: an exception per frame, no picture, and nothing in the log that
 * named the anchor value.
 *
 * Two bits set in the same group is a genuine conflict and still throws.
 */
static int anchor_is_bad(nj_s4 anchor)
{
    int h = (int)anchor & (MIDP_ANCHOR_LEFT | MIDP_ANCHOR_HCENTER |
                           MIDP_ANCHOR_RIGHT);
    int v = (int)anchor & (MIDP_ANCHOR_TOP | MIDP_ANCHOR_VCENTER |
                           MIDP_ANCHOR_BOTTOM | MIDP_ANCHOR_BASELINE);

    /* For a power-of-two group, h & (h - 1) is nonzero iff two bits are set. */
    return (h != 0 && (h & (h - 1)) != 0) || (v != 0 && (v & (v - 1)) != 0);
}


NJFN(g_drawImage)
{
    nj_ref self = NJ_THIS(args);
    nj_ref img = NJ_ARG_REF(args, 0);
    nj_s4 x = NJ_ARG_INT(args, 1);
    nj_s4 y = NJ_ARG_INT(args, 2);
    nj_s4 anchor = NJ_ARG_INT(args, 3);
    nj_image view;
    nj_gfx g;
    nj_surface sc;

    if (!img) {
        return nj_throw(vm, "java/lang/NullPointerException", "image is null");
    }
    if (anchor != -1 &&
        anchor_is_bad(anchor)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "bad horizontal anchor");
    }
    if (!nj_midp_image_view(vm, img, &view)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "image has no pixels");
    }
    if (anchor != -1) {
        int a = midp_anchor_image(anchor);

        if (a & NJ_ANCHOR_HCENTER) { x -= view.width / 2; }
        else if (a & NJ_ANCHOR_RIGHT) { x -= view.width; }
        if (a & NJ_ANCHOR_VCENTER) { y -= view.height / 2; }
        else if (a & NJ_ANCHOR_BOTTOM) { y -= view.height; }
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_region(&g, &view, 0, 0, view.width, view.height,
                       NJ_TRANS_NONE, g.use_xor, g.xor_color, NULL,
                       (int)x, (int)y, NJ_ROP_PAINT);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawRegion)
{
    nj_ref self = NJ_THIS(args);
    nj_ref img = NJ_ARG_REF(args, 0);
    nj_s4 sx = NJ_ARG_INT(args, 1);
    nj_s4 sy = NJ_ARG_INT(args, 2);
    nj_s4 sw = NJ_ARG_INT(args, 3);
    nj_s4 sh = NJ_ARG_INT(args, 4);
    nj_s4 transform = NJ_ARG_INT(args, 5);
    nj_s4 x = NJ_ARG_INT(args, 6);
    nj_s4 y = NJ_ARG_INT(args, 7);
    nj_s4 anchor = NJ_ARG_INT(args, 8);
    nj_image view;
    nj_gfx g;
    nj_surface sc;
    nj_s4 dw, dh;

    if (!img) {
        return nj_throw(vm, "java/lang/NullPointerException", "image is null");
    }
    if (sw < 0 || sh < 0 || sx < 0 || sy < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative source region");
    }
    if (anchor != -1 &&
        anchor_is_bad(anchor)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "bad horizontal anchor");
    }
    if (!nj_midp_image_view(vm, img, &view)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "image has no pixels");
    }
    if (sx + sw > view.width || sy + sh > view.height) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "source region outside the image");
    }
    switch ((int)transform) {
    case NJ_TRANS_ROT90: case NJ_TRANS_ROT270:
    case NJ_TRANS_MIRROR_ROT90: case NJ_TRANS_MIRROR_ROT270:
        dw = sh;
        dh = sw;
        break;
    default:
        dw = sw;
        dh = sh;
        break;
    }
    if (anchor != -1) {
        int a = midp_anchor_image(anchor);

        if (a & NJ_ANCHOR_HCENTER) { x -= dw / 2; }
        else if (a & NJ_ANCHOR_RIGHT) { x -= dw; }
        if (a & NJ_ANCHOR_VCENTER) { y -= dh / 2; }
        else if (a & NJ_ANCHOR_BOTTOM) { y -= dh; }
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    nj_gfx_draw_region(&g, &view, (int)sx, (int)sy, (int)sw, (int)sh,
                       (int)transform, g.use_xor, g.xor_color, NULL,
                       (int)x, (int)y, NJ_ROP_PAINT);
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(g_drawRGB)
{
    /* drawRGB(int[] rgbData, int offset, int scanlength, int x, int y,
     *         int width, int height, boolean processAlpha) */
    nj_ref self = NJ_THIS(args);
    nj_ref arr = NJ_ARG_REF(args, 0);
    nj_s4 offset = NJ_ARG_INT(args, 1);
    nj_s4 scan = NJ_ARG_INT(args, 2);
    nj_s4 x = NJ_ARG_INT(args, 3);
    nj_s4 y = NJ_ARG_INT(args, 4);
    nj_s4 w = NJ_ARG_INT(args, 5);
    nj_s4 h = NJ_ARG_INT(args, 6);
    nj_s4 alpha = NJ_ARG_INT(args, 7);
    nj_u4 *rgb;
    nj_size n;
    nj_image view;
    nj_gfx g;
    nj_surface sc;
    nj_status st;
    nj_s4 rows;
    const nj_u4 *direct;
    int disjoint = 0;

    if (!arr) {
        return nj_throw(vm, "java/lang/NullPointerException", "rgb is null");
    }
    if (w < 0 || h < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException", "negative size");
    }
    if (w == 0 || h == 0) {
        return NJ_OK;
    }
    {
        nj_s8 first = offset;
        nj_s8 last = first + (nj_s8)(h - 1) * scan;
        nj_s8 low = first < last ? first : last;
        nj_s8 high = (first > last ? first : last) + w;
        if (low < 0 || high > arr->length) {
            return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException",
                            "rgb data too short");
        }
        if ((nj_size)w > (nj_size)-1 / sizeof(nj_u4) / (nj_size)h) {
            return nj_throw_oom(vm);
        }
    }

    nj_render_mirror raw_mirror;
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    /* Every drawRGB sample comes from this int[], even when it also backs a
     * mutable Image with a separate high-resolution drawing surface. */
    if (g.mirror) {
        raw_mirror = *g.mirror;
        raw_mirror.lookup = NULL;
        raw_mirror.smooth_assets = 0;
        g.mirror = &raw_mirror;
    }
    direct = arr->kind == NJ_OBJ_ARRAY && arr->aflags == NJ_ARRAY_T_INT ?
        (const nj_u4 *)arr->u.bytes : NULL;
    if (direct && g.surf->stride > 0 && g.surf->height > 0) {
        uintptr_t src = (uintptr_t)direct;
        uintptr_t dst = (uintptr_t)g.surf->pixels;
        nj_u8 src_bytes = (nj_u8)arr->length * sizeof(nj_u4);
        nj_u8 dst_bytes = (nj_u8)g.surf->stride * g.surf->height;
        /* Do not compare unrelated C pointers or add a possibly overflowing
         * end address. Image storage may itself be this Java int[]. */
        disjoint = src <= dst ? (nj_u8)(dst - src) >= src_bytes
                              : (nj_u8)(src - dst) >= dst_bytes;
    }
    if (disjoint) {
        int rop = alpha ? NJ_ROP_PAINT : NJ_ROP_OPAQUE;
        nj_s4 base;
        nj_gfx draw_g = g;
        /* Borrow the Java pixels for this synchronous blit. OPAQUE forces
         * alpha during drawing, including on ARGB targets, without staging.
         * No allocation or GC may occur in the blit. */
        rows = scan >= w ? h : 1;
        if (rows == 1) draw_g.translate_y = 0;
        view.width = scan >= w ? (int)scan : (int)w;
        view.height = (int)rows;
        view.format = NJ_PIXFMT_ARGB8888;
        view.has_alpha = alpha != 0;
        for (base = 0; base < h; base += rows) {
            nj_s8 at = (nj_s8)offset + (nj_s8)base * scan;
            nj_s8 dest_y = (nj_s8)y + base + (rows == 1 ? g.translate_y : 0);
            view.pixels = (nj_u4 *)(direct + at);
            /* width describes the pitch: only the validated w pixels of each
             * row are read, including the unpadded last row of the array. */
            if (dest_y >= (-2147483647L - 1) && dest_y <= 0x7fffffffL)
                nj_gfx_draw_region(&draw_g, &view, 0, 0, (int)w, (int)rows,
                                   NJ_TRANS_NONE, 0, 0, NULL,
                                   (int)x, (int)dest_y, rop);
        }
        gfx_store(vm, self, &g);
        return NJ_OK;
    }

    /* Retain ARGB: dropping alpha here turns transparent sprite backgrounds
     * (for example Asphalt 6's 0x00FF00FF colour key) into solid magenta. */
    n = (nj_size)w * (nj_size)h * sizeof(nj_u4);
    rgb = (nj_u4 *)nj_host_alloc(vm, n);
    rows = h;
    if (!rgb && h > 1 && (!direct || disjoint)) {
        /* Audio samples can fragment a small device's host heap. A single
         * scanline suffices unless the source aliases the destination: that
         * case needs a full snapshot before any destination row is written. */
        rows = 1;
        rgb = (nj_u4 *)nj_host_alloc(vm, (nj_size)w * sizeof(nj_u4));
    }
    if (!rgb) {
        return nj_throw_oom(vm);
    }
    st = NJ_OK;
    view.width = (int)w;
    view.height = (int)rows;
    view.format = NJ_PIXFMT_ARGB8888;
    view.pixels = rgb;
    view.has_alpha = alpha != 0;
    {
        nj_s4 base, row, col;
        nj_gfx draw_g = g;
        if (rows == 1) draw_g.translate_y = 0;
        for (base = 0; base < h; base += rows) {
            for (row = 0; row < rows; row++) {
                for (col = 0; col < w; col++) {
                    nj_u4 at = (nj_u4)((nj_s8)offset + ((nj_s8)base + row) * scan + col);
                    nj_u4 p = direct ? direct[at] : (nj_u4)nj_array_get_int(arr, at);
                    rgb[(nj_size)row * (nj_size)w + (nj_size)col] =
                        alpha ? p : (p | 0xFF000000u);
                }
            }
            nj_s8 dest_y = (nj_s8)y + base + (rows == 1 ? g.translate_y : 0);
            if (dest_y >= (-2147483647L - 1) && dest_y <= 0x7fffffffL)
                nj_gfx_draw_region(&draw_g, &view, 0, 0, (int)w, (int)rows,
                                   NJ_TRANS_NONE, 0, 0, NULL,
                                   (int)x, (int)dest_y, NJ_ROP_PAINT);
        }
    }
    gfx_store(vm, self, &g);
    nj_host_free(vm, rgb);
    return st;
}

/* The source has been validated and the destination clip is surface-bounded.
 * Move packed pixels in place: horizontal overlap is handled by memmove,
 * vertical overlap by visiting rows in the direction that preserves the source. */
static void copy_area_rows(const nj_gfx *g, nj_s8 sx, nj_s8 sy,
                           nj_s8 w, nj_s8 h, nj_s8 dx, nj_s8 dy)
{
    const nj_surface *s = g->surf;
    nj_s8 left = dx, top = dy, right = dx + w, bottom = dy + h;
    nj_s8 clip_right = (nj_s8)g->clip_x + g->clip_w;
    nj_s8 clip_bottom = (nj_s8)g->clip_y + g->clip_h;
    nj_u1 *pixels = s->pixels;
    nj_size bytes;
    int step = dy > sy ? -1 : 1;

    if (left < g->clip_x) left = g->clip_x;
    if (top < g->clip_y) top = g->clip_y;
    if (right > clip_right) right = clip_right;
    if (bottom > clip_bottom) bottom = clip_bottom;
    if (left >= right || top >= bottom || (sx == dx && sy == dy)) return;
    sx += left - dx;
    bytes = (nj_size)(right - left) * s->bpp;
    for (int y = (int)(step < 0 ? bottom - 1 : top); y >= top && y < bottom; y += step) {
        nj_u1 *dst = pixels + (nj_size)y * s->stride + (nj_size)left * s->bpp;
        const nj_u1 *src = pixels + (nj_size)(sy + y - dy) * s->stride + (nj_size)sx * s->bpp;
        memmove(dst, src, bytes);
    }
}

NJFN(g_copyArea)
{
    /* copyArea(int x_src, int y_src, int width, int height, int x_dest,
     *          int y_dest, int anchor) */
    nj_ref self = NJ_THIS(args);
    nj_s8 xs = NJ_ARG_INT(args, 0), ys = NJ_ARG_INT(args, 1);
    nj_s4 w = NJ_ARG_INT(args, 2), h = NJ_ARG_INT(args, 3);
    nj_s8 xd = NJ_ARG_INT(args, 4), yd = NJ_ARG_INT(args, 5);
    nj_s4 anchor = NJ_ARG_INT(args, 6);
    nj_gfx g, physical;
    nj_surface sc;
    int scale;

    if (w < 0 || h < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative size");
    }
    if (anchor != -1 &&
        anchor_is_bad(anchor)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "bad horizontal anchor");
    }
    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    xs += g.translate_x; ys += g.translate_y;
    if (xs < 0 || ys < 0 || xs + w > g.surf->width || ys + h > g.surf->height) {
        return nj_throw(vm, "java/lang/IllegalArgumentException", "source region outside the image");
    }
    if (w == 0 || h == 0) {
        return NJ_OK;
    }
    if (anchor != -1) {
        int a = midp_anchor_image(anchor);

        if (a & NJ_ANCHOR_HCENTER) { xd -= w / 2; }
        else if (a & NJ_ANCHOR_RIGHT) { xd -= w; }
        if (a & NJ_ANCHOR_VCENTER) { yd -= h / 2; }
        else if (a & NJ_ANCHOR_BOTTOM) { yd -= h; }
    }
    xd += g.translate_x; yd += g.translate_y;
    copy_area_rows(&g, xs, ys, w, h, xd, yd);
    scale = nj_gfx_mirror_context(&g, &physical);
    if (scale) {
        copy_area_rows(&physical, xs * scale, ys * scale, (nj_s8)w * scale,
                       (nj_s8)h * scale, xd * scale, yd * scale);
    }
    return NJ_OK;
}

/* ================================================================== */
/* Image natives                                                       */
/* ================================================================== */
/*
 * Image has no public constructor in MIDP: every image comes from a
 * createImage() factory, which fills the fields directly.  This exists only
 * because the compile stubs synthesise a no-arg constructor, and it says so
 * rather than failing with a link error.
 */
NJFN(no_public_constructor)
{
    (void)args;
    (void)ret;
    return nj_throw(vm, "java/lang/UnsupportedOperationException",
                    "use a factory method: Image.createImage(), "
                    "Font.getFont() or Display.getDisplay()");
}

NJFN(img_createImage_wh)
{
    nj_ref img = img_alloc(vm, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1), 1);
    if (!img) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    ret->r = img;
    return NJ_OK;
}

static nj_status img_createImage_img(nj_vm *vm, nj_thread *th, nj_value *args,
                                     nj_value *ret);

/*
 * The compile stubs declare an all-int createImage(int,int,int,int,int,int),
 * which cannot express the source image the real MIDP 2.0 signature requires
 * (createImage(Image, int, int, int, int, int)).  It is bound so that a link
 * failure cannot happen, and it says clearly what to call instead.
 */
NJFN(img_createImage_sixints)
{
    NJ_UNUSED(args);
    NJ_UNUSED(ret);
    return nj_throw(vm, "java/lang/IllegalArgumentException",
                    "use createImage(Image source, int x, int y, int width, "
                    "int height, int transform)");
}

/* createImage(Image source): an immutable copy of the whole image. */
NJFN(img_createImage_copy)
{
    nj_value a[6];
    a[0] = args[0];
    a[1].i = 0;
    a[2].i = 0;
    a[3].i = 0;
    a[4].i = 0;
    a[5].i = 0;
    {
        int w = 0, h = 0;
        if (!img_dims(vm, NJ_ARG_REF(args, 0), &w, &h)) {
            return nj_throw(vm, "java/lang/NullPointerException", "source is null");
        }
        a[3].i = w;
        a[4].i = h;
    }
    return img_createImage_img(vm, th, a, ret);
}

NJFN(img_createImage_img)
{
    /* createImage(Image source, int x, int y, int width, int height,
     *             int transform) */
    nj_ref src = NJ_ARG_REF(args, 0);
    nj_s4 x = NJ_ARG_INT(args, 1);
    nj_s4 y = NJ_ARG_INT(args, 2);
    nj_s4 w = NJ_ARG_INT(args, 3);
    nj_s4 h = NJ_ARG_INT(args, 4);
    nj_s4 transform = NJ_ARG_INT(args, 5);
    nj_image view;
    nj_ref out;
    nj_surface dest;
    nj_gfx g;
    nj_s4 dw, dh;
    int rotated;

    if (!src) {
        return nj_throw(vm, "java/lang/NullPointerException", "source is null");
    }
    if (w <= 0 || h <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "image dimensions must be positive");
    }
    if (x < 0 || y < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative source origin");
    }
    if (!nj_midp_image_view(vm, src, &view)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "source image has no pixels");
    }
    if (w > view.width - x || h > view.height - y) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "source region outside the image");
    }
    /*
     * The quarter turns swap the dimensions: createImage(src, x, y, w, h,
     * TRANS_ROT90) produces an image h wide and w high, because every pixel of
     * the w x h source region is rotated into it.  Allocating w x h for those
     * transforms was wrong twice over - the caller got the wrong size, and the
     * copy below indexed the source with a coordinate that ran off the row
     * (tests/games/三国赤壁小乔秘史_7976.jar asked for TRANS_ROT270, and the read
     * at ux = w - 1 - j went negative on the first destination row, which is a
     * segmentation fault rather than an exception).
     */
    rotated = (transform == NJ_TRANS_ROT90 ||
               transform == NJ_TRANS_MIRROR_ROT90 ||
               transform == NJ_TRANS_ROT270 ||
               transform == NJ_TRANS_MIRROR_ROT270);
    dw = rotated ? h : w;
    dh = rotated ? w : h;
    out = img_alloc(vm, (int)dw, (int)dh, 0);
    if (!out) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    if (!nj_midp_surface(vm, out, &dest)) return NJ_ERR;
    nj_m3g_flush_why(vm, NJ_M3G_FLUSH_READBACK);
    nj_gfx_init(&g, &dest);
    /* Bitmap assets need only their original pixels. A drawn source also
     * carries its physical samples through the same sprite transformation. */
    if (nj_midp_hd_source(vm, &view)) g.mirror = nj_midp_hd_target(vm, &dest);
    nj_gfx_draw_image_rop(&g, &view, 0, 0, x, y, w, h, NJ_ROP_SET, transform);
    ret->r = out;
    return NJ_OK;
}

/*
 * Three tiny formatters.  This file has no stdio - core and midp code is
 * expected to work without libc - and the error paths that need to explain
 * themselves are not hot, so a dozen lines beat pulling in a printf.
 */
static int fmt_put(char *buf, int at, const char *s)
{
    while (*s) {
        buf[at++] = *s++;
    }
    return at;
}

/*
 * Like fmt_put, but stops before cap.  The strings this carries are the
 * provider's - a port's own decoder writes them - so the copy is bounded by
 * the buffer here rather than by the caller's promise.
 */
static int fmt_put_max(char *buf, int at, int cap, const char *s)
{
    while (*s && at < cap) {
        buf[at++] = *s++;
    }
    return at;
}

static int fmt_u4(char *buf, int at, nj_u4 v)
{
    char tmp[12];
    int n = 0;

    do {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0u && n < (int)sizeof(tmp));
    while (n > 0) {
        buf[at++] = tmp[--n];
    }
    return at;
}

static int fmt_hex2(char *buf, int at, nj_u4 b)
{
    static const char hex[] = "0123456789abcdef";

    buf[at++] = hex[(b >> 4) & 0xFu];
    buf[at++] = hex[b & 0xFu];
    return at;
}

/*
 * Byte-array form: decode PNG (or JPEG) through the per-VM codec registry.
 *
 * The registry hands back a host-allocated nj_image; the pixels are copied
 * into a Java int[] (which the GC then owns) and the host block is released, so
 * nothing outside the Java heap outlives the call.
 */
/* Codec error strings describe content, not allocation status. Track actual
 * host allocation failures so malformed bytes and an exhausted device do not
 * become the same Java exception. The provider still uses VM-owned storage. */
typedef struct img_decode_alloc {
    nj_vm *vm;
    int failed;
} img_decode_alloc;

static void *img_decode_alloc_mem(void *ud, nj_size bytes)
{
    img_decode_alloc *a = (img_decode_alloc *)ud;
    void *p = nj_host_alloc(a->vm, bytes);
    if (!p) { a->failed = 1; }
    return p;
}

static void img_decode_free_mem(void *ud, void *p)
{
    img_decode_alloc *a = (img_decode_alloc *)ud;
    nj_host_free(a->vm, p);
}

static nj_status img_decode_into(nj_vm *vm, nj_ref arr, nj_s4 off, nj_s4 len,
                                 const char *format_exception, nj_ref *out)
{
    nj_image *dec;
    nj_ref img;
    const char *why;
    nj_codec_req req;
    img_decode_alloc allocation;

    if (!arr) {
        return nj_throw(vm, "java/lang/NullPointerException", "data is null");
    }
    if (off < 0 || len < 0 || (nj_u4)off > arr->length ||
        (nj_u4)len > arr->length - (nj_u4)off) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (len == 0) {
        return nj_throw(vm, format_exception, "no image data");
    }
    why = NULL;
    allocation.vm = vm;
    allocation.failed = 0;
    memset(&req, 0, sizeof(req));
    req.data = arr->u.bytes + off;
    req.size = (nj_u4)len;
    req.vm = vm;
    req.alloc = img_decode_alloc_mem;
    req.dealloc = img_decode_free_mem;
    req.ud = &allocation;
    req.want_alpha = 1;
    req.out_format = NJ_CODEC_OUT_ANY;
    req.err = &why;
    dec = nj_image_decode(vm, &req, &why);
    if (nj_has_exception(vm)) {
        if (dec) { nj_image_release(vm, dec); }
        return NJ_ERR;
    }
    if (!dec || !dec->pixels || dec->width <= 0 || dec->height <= 0) {
        char msg[256];
        int n;
        int i;
        const nj_u1 *p = (const nj_u1 *)arr->u.bytes + off;

        if (dec) {
            nj_image_release(vm, dec);
        }
        if (allocation.failed) {
            return nj_throw_oom(vm);
        }
        /*
         * Say what was offered.  "cannot decode image" with no clue sent a
         * whole debugging round into the decoder, while the bytes turned out
         * not to be an image at all - a game that encrypts its own resources
         * hands its ciphertext to this function and expects the phone to cope.
         * The length and the first four bytes settle that question at once.
         */
        n = fmt_put(msg, 0, "cannot decode image: ");
        n = fmt_u4(msg, n, (nj_u4)len);
        n = fmt_put(msg, n, " bytes starting ");
        n = fmt_hex2(msg, n, len > 0 ? p[0] : 0u);
        for (i = 1; i < 4; i++) {
            n = fmt_put(msg, n, " ");
            n = fmt_hex2(msg, n, (nj_u4)len > (nj_u4)i ? p[i] : 0u);
        }
        msg[n] = '\0';
        /*
         * And what the decoder said, when a provider said anything.  Without
         * this the MIDlet sees "cannot decode image" for both "this build has
         * no PNG decoder" and "those bytes are not a PNG", which are the two
         * answers a port needs to tell apart.
         */
        if (why != NULL && why[0] != '\0') {
            n = fmt_put(msg, n, ": ");
            n = fmt_put_max(msg, n, (int)sizeof(msg) - 1, why);
            msg[n] = '\0';
        }
        return nj_throw(vm, format_exception, msg);
    }
    img = nj_midp_image_adopt(vm, dec->pixels, dec->width, dec->height);
    nj_image_release(vm, dec);
    if (!img) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    *out = img;
    return NJ_OK;
}

/*
 * Image.createImage(InputStream).
 *
 * Reads the stream to its end and hands the bytes to the array form, so
 * there is one decoder rather than two.  The buffer grows from 8 KiB
 * instead of being preallocated at a guess: a fixed 4 MiB buffer once hung
 * a MIDlet on a 4 MiB heap, and a sprite sheet is usually far smaller.
 *
 * The array is rooted because every read() may allocate, and img_decode_into
 * runs before the root is released for the same reason.
 */
#define NJ_IMG_STREAM_CHUNK 8192u

NJFN(img_createImage_stream)
{
    nj_ref in = NJ_ARG_REF(args, 0);
    nj_ref bytes;
    nj_ref out = NULL;
    nj_u4 cap = NJ_IMG_STREAM_CHUNK;
    nj_u4 len = 0u;
    nj_u4 mark;
    nj_status st;

    if (!in) {
        (void)nj_throw(vm, "java/lang/NullPointerException", "stream is null");
        return NJ_ERR;
    }
    bytes = nj_byte_array_new(vm, cap);
    if (!bytes) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    mark = nj_root_mark(vm);
    bytes = nj_root(vm, bytes);
    if (nj_root_mark(vm) != mark + 1u) {
        nj_root_release(vm, mark);
        return nj_throw_oom(vm);
    }
    for (;;) {
        nj_value r;
        nj_s4 b;

        st = nj_call(vm, in, "java/io/InputStream", "read", "()I", NULL, &r);
        if (st != NJ_OK) {
            nj_root_release(vm, mark);
            return st;
        }
        b = r.i;
        if (b < 0) {
            break;
        }
        if (len == cap) {
            nj_ref bigger = nj_byte_array_new(vm, cap * 2u);
            nj_u4 before = nj_root_mark(vm);

            if (!bigger) {
                nj_root_release(vm, mark);
                return vm->exception ? NJ_ERR : nj_throw_oom(vm);
            }
            memcpy(bigger->u.bytes, bytes->u.bytes, len);
            bytes = nj_root(vm, bigger);
            if (nj_root_mark(vm) != before + 1u) {
                nj_root_release(vm, mark);
                return nj_throw_oom(vm);
            }
            cap *= 2u;
        }
        ((unsigned char *)bytes->u.bytes)[len++] = (unsigned char)(nj_u4)b;
    }
    st = img_decode_into(vm, bytes, 0, (nj_s4)len, "java/io/IOException", &out);
    nj_root_release(vm, mark);
    if (st != NJ_OK) {
        return st;
    }
    ret->r = out;
    return NJ_OK;
}

NJFN(img_createImage_bytes)
{
    nj_ref out = NULL;
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_status st;

    /* Preserve the legacy four-argument extension's zero-length policy.
     * Validate off before subtracting, including INT_MIN. */
    if (len == 0 && NJ_ARG_REF(args, 0) && off >= 0 &&
        (nj_u4)off <= NJ_ARG_REF(args, 0)->length) {
        len = (nj_s4)NJ_ARG_REF(args, 0)->length - off;
    }
    st = img_decode_into(vm, NJ_ARG_REF(args, 0), off, len,
                         "java/lang/IllegalArgumentException", &out);
    if (st != NJ_OK) {
        return st;
    }
    ret->r = out;
    return NJ_OK;
}

NJFN(img_createImage_bytes3)
{
    nj_ref out = NULL;
    nj_status st = img_decode_into(vm, NJ_ARG_REF(args, 0), NJ_ARG_INT(args, 1),
                                   NJ_ARG_INT(args, 2),
                                   "java/lang/IllegalArgumentException", &out);
    if (st != NJ_OK) {
        return st;
    }
    ret->r = out;
    return NJ_OK;
}

NJFN(img_createImage_name)
{
    nj_ref name = NJ_ARG_REF(args, 0);
    nj_app *app = (nj_app *)vm->loader_ud;
    char small_name[256];
    char *cname = small_name;
    int required;
    nj_u4 n = 0u;
    void *data = NULL;
    nj_image *dec = NULL;
    const char *why = NULL;
    nj_ref out;
    img_decode_alloc allocation;
    nj_codec_req req;
    nj_status st;

    if (!name) {
        return nj_throw(vm, "java/lang/NullPointerException", "name is null");
    }
    if (!app) {
        return nj_throw(vm, "java/io/IOException", "no application is loaded");
    }
    /* Converter length is an int and each UTF-16 unit uses at most 3 bytes. */
    if (nj_string_length(name) > 0x7fffffffu / 3u) {
        return nj_throw_oom(vm);
    }
    required = nj_string_to_utf8(name, small_name, (int)sizeof(small_name));
    if (required <= 0) {
        return nj_throw(vm, "java/io/IOException", "bad resource name");
    }
    if (required >= (int)sizeof(small_name)) {
        if (required == 0x7fffffff) { return nj_throw_oom(vm); }
        cname = (char *)nj_host_alloc(vm, (nj_size)required + 1u);
        if (!cname) { return nj_throw_oom(vm); }
        (void)nj_string_to_utf8(name, cname, required + 1);
    }
    data = nj_app_resource(vm, app, cname, &n);
    if (!data || n == 0u) {
        st = nj_throw(vm, "java/io/IOException", cname);
        goto done;
    }
    /* Match byte[]/stream decode: keep provider exceptions and distinguish a
     * failed allocator hook from malformed image bytes. */
    allocation.vm = vm;
    allocation.failed = 0;
    memset(&req, 0, sizeof(req));
    req.data = data;
    req.size = n;
    req.vm = vm;
    req.alloc = img_decode_alloc_mem;
    req.dealloc = img_decode_free_mem;
    req.ud = &allocation;
    req.want_alpha = 1;
    req.out_format = NJ_CODEC_OUT_ANY;
    req.err = &why;
    dec = nj_image_decode(vm, &req, &why);
    nj_host_free(vm, data);
    data = NULL;
    if (nj_has_exception(vm)) { st = NJ_ERR; goto done; }
    if (!dec || !dec->pixels || dec->width <= 0 || dec->height <= 0) {
        if (allocation.failed) { st = nj_throw_oom(vm); goto done; }
        if (why != NULL && why[0] != '\0') {
            char msg[256];
            int at = fmt_put_max(msg, 0, (int)sizeof(msg) - 1, cname);
            at = fmt_put_max(msg, at, (int)sizeof(msg) - 1, ": ");
            at = fmt_put_max(msg, at, (int)sizeof(msg) - 1, why);
            msg[at] = '\0';
            st = nj_throw(vm, "java/io/IOException", msg);
        } else {
            st = nj_throw(vm, "java/io/IOException", cname);
        }
        goto done;
    }
    out = nj_midp_image_adopt(vm, dec->pixels, dec->width, dec->height);
    if (!out) { st = vm->exception ? NJ_ERR : nj_throw_oom(vm); goto done; }
    ret->r = out;
    st = NJ_OK;

done:
    if (dec) { nj_image_release(vm, dec); }
    nj_host_free(vm, data);
    /* nj_throw copied any message before the dynamic name is freed. */
    if (cname != small_name) { nj_host_free(vm, cname); }
    return st;
}

NJFN(img_createRGBImage)
{
    nj_ref arr = NJ_ARG_REF(args, 0);
    nj_s4 w = NJ_ARG_INT(args, 1);
    nj_s4 h = NJ_ARG_INT(args, 2);
    nj_s4 process_alpha = NJ_ARG_INT(args, 3);
    nj_ref out;
    nj_u4 *dst;
    nj_s4 i, n;

    if (!arr) {
        return nj_throw(vm, "java/lang/NullPointerException", "rgb is null");
    }
    if (w <= 0 || h <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "image dimensions must be positive");
    }
    if (!img_pixels_fit((int)w, (int)h)) {
        return nj_throw_oom(vm);
    }
    n = w * h;
    if ((nj_u4)n > arr->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    out = img_alloc(vm, (int)w, (int)h, 0);
    if (!out) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    dst = nj_midp_image_pixels(vm, out);
    if (!dst) {
        return nj_throw(vm, "java/lang/InternalError", "created image has no pixels");
    }
    for (i = 0; i < n; i++) {
        nj_u4 p = (nj_u4)nj_array_get_int(arr, (nj_u4)i);
        nj_u4 a = process_alpha ? ((p >> 24) & 0xFFu) : 0xFFu;
        dst[i] = (a << 24) | (p & 0x00FFFFFFu);
    }
    ret->r = out;
    return NJ_OK;
}

NJFN(img_getWidth)
{
    int w = 0;
    if (!img_dims(vm, NJ_THIS(args), &w, NULL)) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    ret->i = w;
    return NJ_OK;
}

NJFN(img_getHeight)
{
    int h = 0;
    if (!img_dims(vm, NJ_THIS(args), NULL, &h)) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    ret->i = h;
    return NJ_OK;
}

NJFN(img_isMutable)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_IMAGE, F_IMG_MUT, D_BOOL) ? 1 : 0;
    return NJ_OK;
}

NJFN(img_getGraphics)
{
    nj_ref self = NJ_THIS(args);
    nj_ref g;

    if (!fget(vm, self, NJ_C_IMAGE, F_IMG_MUT, D_BOOL)) {
        return nj_throw(vm, "java/lang/IllegalStateException",
                        "image is immutable");
    }
    g = gfx_new(vm, self);
    if (!g) {
        return new_failed(vm);
    }
    ret->r = g;
    return NJ_OK;
}

/* A Graphics onto `image` without the mutable-image check: the LCDUI paint
 * path draws into backing images that are deliberately not exposed as mutable
 * Images, and the Nokia CanvasItem compositor needs the same facility. */
nj_ref nj_midp_image_graphics(nj_vm *vm, nj_ref image)
{
    if (!image) {
        return NULL;
    }
    return gfx_new(vm, image);
}

NJFN(img_getRGB)
{
    nj_ref self = NJ_THIS(args);
    nj_ref dst = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 scan = NJ_ARG_INT(args, 2);
    nj_s4 x = NJ_ARG_INT(args, 3);
    nj_s4 y = NJ_ARG_INT(args, 4);
    nj_s4 w = NJ_ARG_INT(args, 5);
    nj_s4 h = NJ_ARG_INT(args, 6);
    nj_u4 *px;
    int iw = 0, ih = 0;
    nj_s4 row, col;

    if (!dst) {
        return nj_throw(vm, "java/lang/NullPointerException", "rgb is null");
    }
    if (!img_dims(vm, self, &iw, &ih)) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (w < 0 || h < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException", "negative size");
    }
    if (x < 0 || y < 0) {
        x = 0;
        y = 0;
    }
    if (x + w > iw) { w = iw - x; }
    if (y + h > ih) { h = ih - y; }
    if (w < 0) { w = 0; }
    if (h < 0) { h = 0; }
    /* Queued Graphics3D draws must land before Java observes the pixels. */
    nj_m3g_flush_why(vm, NJ_M3G_FLUSH_READBACK);
    px = nj_midp_image_pixels(vm, self);
    if (!px) {
        return nj_throw(vm, "java/lang/IllegalStateException", "image has no pixels");
    }
    for (row = 0; row < h; row++) {
        for (col = 0; col < w; col++) {
            nj_s4 di = off + row * scan + col;
            if (di < 0 || (nj_u4)di >= dst->length) {
                return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
            }
            nj_array_set_int(dst, (nj_u4)di,
                             (nj_s4)px[(nj_size)(y + row) * (nj_size)iw +
                                       (nj_size)(x + col)]);
        }
    }
    return NJ_OK;
}

/* ================================================================== */
/* Text helpers                                                        */
/* ================================================================== */
/*
 * Drawing text means taking a Java char[] callback.  These helpers centralise
 * the awkward parts: measuring, anchoring, and the UTF-16 array conversion the
 * Font/Gauge widgets need.
 */
static int text_width(nj_vm *vm, nj_ref font_obj, nj_ref str)
{
    const nj_font *f;

    if (!str) {
        return 0;
    }
    f = nj_midp_font_for(vm, font_obj);
    if (!f) {
        return 0;
    }
    return nj_font_string_width(f, nj_string_chars(str), (int)nj_string_len(str));
}

/* Draw a whole String, positioned by the renderer's own NJ_ANCHOR_* bits.
 * Every caller here is internal and already speaks that encoding; a value that
 * came from a MIDlet must go through midp_anchor() first. */
static void text_draw(nj_gfx *g, nj_ref str, int x, int y, int anchor)
{
    if (!str) {
        return;
    }
    nj_gfx_draw_text(g, nj_string_chars(str), (int)nj_string_len(str), x, y,
                     anchor);
}



/* ================================================================== */
/* Font                                                                */
/* ================================================================== */
/*
 * Font objects are interned: NFont.getFont() must return the *same* object for
 * equal parameters, because games compare Fonts with == and use them as
 * hashtable keys.  The registry is a Java Object[] in a static field of Font,
 * so it belongs to the VM and dies with it.
 *
 * The index encodes the request:  (faceGroup * 8 + style) * 3 + sizeGroup,
 * stored at array slot index+1 (slot 0 stays null).
 */
#define FONT_FACES 3
#define FONT_STYLES 8
#define FONT_SIZES 3

static int font_size_group(nj_s4 size)
{
    switch ((int)size) {
    case 8:  return 0;   /* SIZE_SMALL  */
    case 16: return 2;   /* SIZE_LARGE  */
    default: return 1;   /* SIZE_MEDIUM */
    }
}

static int font_face_group(nj_s4 face)
{
    switch ((int)face) {
    case 32: return 1;   /* FACE_MONOSPACED   */
    case 64: return 2;   /* FACE_PROPORTIONAL */
    default: return 0;   /* FACE_SYSTEM       */
    }
}

/* Look up (and if necessary build) the interned Font for these parameters. */
static nj_ref font_intern(nj_vm *vm, nj_s4 face, nj_s4 style, nj_s4 size)
{
    int idx;
    nj_ref cache;
    nj_ref f;

    if ((style & ~7) != 0) {
        (void)nj_throw(vm, "java/lang/IllegalArgumentException",
                       "illegal font style");
        return NULL;
    }
    idx = (font_face_group(face) * FONT_STYLES + (int)(style & 7)) * FONT_SIZES +
          font_size_group(size);
    cache = rgets(vm, NJ_C_FONT, "sCache", D_OBJARR);
    if (!cache || (nj_s4)cache->length <= idx + 1) {
        nj_ref nc = nj_object_array_new(vm, "java/lang/Object",
                                        (nj_u4)(idx + 1 + 8));
        nj_u4 i;
        if (!nc) {
            return NULL;
        }
        if (cache) {
            for (i = 0u; i < cache->length; i++) {
                nj_array_set_ref(nc, i, nj_array_get_ref(cache, i));
            }
        }
        rputs(vm, NJ_C_FONT, "sCache", D_OBJARR, nc);
        cache = nc;
    }
    f = nj_array_get_ref(cache, (nj_u4)(idx + 1));
    if (f) {
        return f;
    }
    f = nj_object_new(vm, NJ_C_FONT);
    if (!f) {
        return NULL;
    }
    fput(vm, f, NJ_C_FONT, F_FONT_FACE, D_INT, face);
    fput(vm, f, NJ_C_FONT, F_FONT_STYLE, D_INT, style);
    fput(vm, f, NJ_C_FONT, F_FONT_SIZE, D_INT, size);
    nj_array_set_ref(cache, (nj_u4)(idx + 1), f);
    return f;
}

NJFN(font_getFontStatic1)
{
    /* getFont(int style) - the face and size default to SYSTEM / MEDIUM. */
    nj_ref f = font_intern(vm, 0, NJ_ARG_INT(args, 0), 0);
    if (!f) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    rputs(vm, NJ_C_FONT, "sDefault", D_FONT, f);
    ret->r = f;
    return NJ_OK;
}

NJFN(font_getDefaultFont)
{
    nj_ref f = rgets(vm, NJ_C_FONT, "sDefault", D_FONT);
    if (!f) {
        f = font_intern(vm, 0, 0, 0);
        if (!f) {
            return vm->exception ? NJ_ERR : nj_throw_oom(vm);
        }
        rputs(vm, NJ_C_FONT, "sDefault", D_FONT, f);
    }
    ret->r = f;
    return NJ_OK;
}

NJFN(font_getFontStatic3)
{
    nj_ref f = font_intern(vm, NJ_ARG_INT(args, 0), NJ_ARG_INT(args, 1),
                           NJ_ARG_INT(args, 2));
    if (!f) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    ret->r = f;
    return NJ_OK;
}

NJFN(font_getFace)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_FACE, D_INT);
    return NJ_OK;
}

NJFN(font_getStyle)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_STYLE, D_INT);
    return NJ_OK;
}

NJFN(font_getSize)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_SIZE, D_INT);
    return NJ_OK;
}

NJFN(font_isPlain)
{
    ret->i = (fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_STYLE, D_INT) == 0) ? 1 : 0;
    return NJ_OK;
}

NJFN(font_isBold)
{
    ret->i = (fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_STYLE, D_INT) & 1) ? 1 : 0;
    return NJ_OK;
}

NJFN(font_isItalic)
{
    ret->i = (fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_STYLE, D_INT) & 2) ? 1 : 0;
    return NJ_OK;
}

NJFN(font_isUnderlined)
{
    ret->i = (fget(vm, NJ_THIS(args), NJ_C_FONT, F_FONT_STYLE, D_INT) & 4) ? 1 : 0;
    return NJ_OK;
}

NJFN(font_getHeight)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    ret->i = f ? f->height : 0;
    return NJ_OK;
}

NJFN(font_getBaselinePosition)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    ret->i = f ? f->ascent : 0;
    return NJ_OK;
}

NJFN(font_getAscent)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    ret->i = f ? f->ascent : 0;
    return NJ_OK;
}

NJFN(font_getDescent)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    ret->i = f ? f->descent : 0;
    return NJ_OK;
}

NJFN(font_charWidth)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    ret->i = f ? nj_font_char_width(f, (nj_u2)NJ_ARG_INT(args, 0)) : 0;
    return NJ_OK;
}

NJFN(font_charsWidth)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    nj_ref arr = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);

    if (!arr) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > arr->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    ret->i = f ? nj_font_string_width(f, (const nj_u2 *)arr->u.bytes + off,
                                      (int)len) : 0;
    return NJ_OK;
}

NJFN(font_stringWidth)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    nj_ref s = NJ_ARG_REF(args, 0);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    ret->i = f ? nj_font_string_width(f, nj_string_chars(s),
                                      (int)nj_string_len(s)) : 0;
    return NJ_OK;
}

NJFN(font_substringWidth)
{
    const nj_font *f = nj_midp_font_for(vm, NJ_THIS(args));
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > nj_string_len(s)) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    ret->i = f ? nj_font_string_width(f, nj_string_chars(s) + off, (int)len) : 0;
    return NJ_OK;
}

/* ================================================================== */
/* Command / Ticker                                                    */
/* ================================================================== */
/*
 * Command(String label, int commandType, int priority)
 *   args: [0] label, [1] commandType, [2] priority
 */
NJFN(cmd_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);

    if (!label) {
        return nj_throw(vm, "java/lang/NullPointerException", "label is null");
    }
    fput(vm, self, NJ_C_COMMAND, "cmdType", D_INT, NJ_ARG_INT(args, 1));
    rput(vm, self, NJ_C_COMMAND, "cmdLabel", D_STR, label);
    fput(vm, self, NJ_C_COMMAND, "cmdPriority", D_INT, NJ_ARG_INT(args, 2));
    fput(vm, self, NJ_C_COMMAND, "cmdLongLabel", D_INT, 0);
    rput(vm, self, NJ_C_COMMAND, "cmdLong", D_STR, NULL);
    fput(vm, self, NJ_C_COMMAND, "cmdMnemonic", D_INT, 0);
    return NJ_OK;
}

/*
 * Command(String longLabel, int commandType, int priority, int mnemonic)
 *   args: [0] longLabel, [1] commandType, [2] priority, [3] mnemonic
 * There is no separate short label in this overload, so getLabel() answers with
 * the long one, exactly as a device does.
 */
NJFN(cmd_init_long)
{
    nj_ref self = NJ_THIS(args);
    nj_ref longl = NJ_ARG_REF(args, 0);

    if (!longl) {
        return nj_throw(vm, "java/lang/NullPointerException", "label is null");
    }
    fput(vm, self, NJ_C_COMMAND, "cmdType", D_INT, NJ_ARG_INT(args, 1));
    rput(vm, self, NJ_C_COMMAND, "cmdLabel", D_STR, longl);
    fput(vm, self, NJ_C_COMMAND, "cmdPriority", D_INT, NJ_ARG_INT(args, 2));
    fput(vm, self, NJ_C_COMMAND, "cmdLongLabel", D_INT, 1);
    rput(vm, self, NJ_C_COMMAND, "cmdLong", D_STR, longl);
    fput(vm, self, NJ_C_COMMAND, "cmdMnemonic", D_INT, NJ_ARG_INT(args, 3));
    return NJ_OK;
}

/*
 * Command(String label, String longLabel, int commandType, int priority)
 *   args: [0] label, [1] longLabel, [2] commandType, [3] priority
 * Both labels are kept: getLabel() answers with the short one and
 * getLongLabel() with the long one.  A null longLabel means "no long form" and
 * leaves getLongLabel() falling back to the short label.
 */
NJFN(cmd_init_labels)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);
    nj_ref longl = NJ_ARG_REF(args, 1);

    if (!label) {
        return nj_throw(vm, "java/lang/NullPointerException", "label is null");
    }
    fput(vm, self, NJ_C_COMMAND, "cmdType", D_INT, NJ_ARG_INT(args, 2));
    rput(vm, self, NJ_C_COMMAND, "cmdLabel", D_STR, label);
    fput(vm, self, NJ_C_COMMAND, "cmdPriority", D_INT, NJ_ARG_INT(args, 3));
    fput(vm, self, NJ_C_COMMAND, "cmdLongLabel", D_INT, longl ? 1 : 0);
    rput(vm, self, NJ_C_COMMAND, "cmdLong", D_STR, longl);
    fput(vm, self, NJ_C_COMMAND, "cmdMnemonic", D_INT, 0);
    return NJ_OK;
}

NJFN(cmd_getCommandType)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_COMMAND, "cmdType", D_INT);
    return NJ_OK;
}

NJFN(cmd_getPriority)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_COMMAND, "cmdPriority", D_INT);
    return NJ_OK;
}

NJFN(cmd_getLabel)
{
    nj_ref l = rget(vm, NJ_THIS(args), NJ_C_COMMAND, "cmdLabel", D_STR);
    if (l && !fget(vm, NJ_THIS(args), NJ_C_COMMAND, "cmdLongLabel", D_INT)) {
        ret->r = l;
        return NJ_OK;
    }
    /* The UI passes the full label; a long-labelled command still answers with
     * its short form from getLabel(). */
    ret->r = l;
    return NJ_OK;
}

NJFN(cmd_getLongLabel)
{
    nj_ref self = NJ_THIS(args);
    nj_ref l = rget(vm, self, NJ_C_COMMAND, "cmdLong", D_STR);
    if (!l) {
        l = rget(vm, self, NJ_C_COMMAND, "cmdLabel", D_STR);
    }
    ret->r = l;
    return NJ_OK;
}

/*
 * compareTo(Command) - not in MIDP, but games sort their own command lists and
 * expect the same ordering the device uses: by type, then priority, then
 * insertion order.
 */
NJFN(cmd_compareTo)
{
    nj_ref self = NJ_THIS(args);
    nj_ref other = NJ_ARG_REF(args, 0);
    nj_s4 t1, t2, p1, p2;

    if (!other) {
        return nj_throw(vm, "java/lang/NullPointerException", "command is null");
    }
    t1 = fget(vm, self, NJ_C_COMMAND, "cmdType", D_INT);
    t2 = fget(vm, other, NJ_C_COMMAND, "cmdType", D_INT);
    p1 = fget(vm, self, NJ_C_COMMAND, "cmdPriority", D_INT);
    p2 = fget(vm, other, NJ_C_COMMAND, "cmdPriority", D_INT);
    if (p1 != p2) {
        ret->i = (p1 < p2) ? -1 : 1;
        return NJ_OK;
    }
    if (t1 != t2) {
        ret->i = (t1 < t2) ? -1 : 1;
        return NJ_OK;
    }
    ret->i = 0;
    return NJ_OK;
}

NJFN(ticker_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    rput(vm, self, NJ_C_TICKER, "tkString", D_STR, s);
    fput(vm, self, NJ_C_TICKER, "tkPhase", D_INT, 0);
    return NJ_OK;
}

NJFN(ticker_getString)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_TICKER, "tkString", D_STR);
    return NJ_OK;
}

NJFN(ticker_setString)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    rput(vm, self, NJ_C_TICKER, "tkString", D_STR, s);
    return NJ_OK;
}

/* ================================================================== */
/* Command dispatch                                                    */
/* ================================================================== */
/*
 * Commands live in a java.util.Vector (dCommands) exactly as nj_midp.h fixes
 * it.  The helpers below build a plain Object[] snapshot for the duration of a
 * dispatch so that dispatching cannot be disturbed by a listener that adds or
 * removes commands - the classic "modify while iterating" bug in a UI toolkit.
 */
static nj_ref cmd_vector(nj_vm *vm, nj_ref displayable)
{
    return rget(vm, displayable, NJ_C_DISPLAYABLE, F_D_COMMANDS, D_VECTOR);
}

static int cmd_count(nj_vm *vm, nj_ref displayable)
{
    nj_ref v = cmd_vector(vm, displayable);
    nj_s4 n;

    if (!v) {
        return 0;
    }
    n = nj_call_int(vm, v, "java/util/Vector", "size", "()I", NULL);
    if (vm->exception) {
        nj_clear_exception(vm);
        return 0;
    }
    return (int)n;
}

static nj_ref cmd_at(nj_vm *vm, nj_ref displayable, int index)
{
    nj_ref v = cmd_vector(vm, displayable);
    nj_value a[1];

    if (!v) {
        return NULL;
    }
    a[0].i = index;
    return nj_call_ref(vm, v, "java/util/Vector", "elementAt",
                       "(I)Ljava/lang/Object;", a);
}

/* Snapshot of the commands, or NULL when there are none. */
static nj_ref cmd_snapshot(nj_vm *vm, nj_ref displayable, int *out_count)
{
    int n = cmd_count(vm, displayable);
    int i;
    nj_ref arr;

    if (out_count) {
        *out_count = 0;
    }
    if (n <= 0) {
        return NULL;
    }
    if (n > 64) {
        n = 64;
    }
    arr = nj_object_array_new(vm, "java/lang/Object", (nj_u4)n);
    if (!arr) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        nj_ref c = cmd_at(vm, displayable, i);
        if (!c) {
            continue;
        }
        nj_array_set_ref(arr, (nj_u4)i, c);
    }
    if (out_count) {
        *out_count = n;
    }
    return arr;
}

/* Legacy Canvas command ordering: highest priority first. */
static nj_ref cmd_default(nj_vm *vm, nj_ref displayable, int *out_index)
{
    nj_ref arr;
    int n = 0, i;
    int best = -1;
    nj_s4 best_pri = 0;
    nj_s4 best_type = 0;

    if (out_index) {
        *out_index = -1;
    }
    if (!displayable) {
        return NULL;
    }
    arr = cmd_snapshot(vm, displayable, &n);
    if (!arr) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        nj_ref c = nj_array_get_ref(arr, (nj_u4)i);
        nj_s4 pri, type;
        if (!c) {
            continue;
        }
        pri = fget(vm, c, NJ_C_COMMAND, "cmdPriority", D_INT);
        type = fget(vm, c, NJ_C_COMMAND, "cmdType", D_INT);
        if (best < 0 || pri < best_pri ||
            (pri == best_pri && type < best_type)) {
            best = i;
            best_pri = pri;
            best_type = type;
        }
    }
    if (best < 0) {
        return NULL;
    }
    if (out_index) {
        *out_index = best;
    }
    return nj_array_get_ref(arr, (nj_u4)best);
}

/* Built-in screens reserve the right soft key for a dismiss command. Keep
 * priority ordering within each group, so an equal-priority CANCEL cannot
 * hide OK (as in the registration editor used by Xiayi OL). Rendering and
 * dispatch use this same assignment; Canvas key conventions remain separate. */
static void screen_commands(nj_vm *vm, nj_ref displayable,
                            nj_ref *left, nj_ref *right)
{
    int n = 0, i;
    nj_ref arr = cmd_snapshot(vm, displayable, &n);
    nj_ref best[2] = {NULL, NULL};
    nj_s4 priority[2] = {0, 0}, type[2] = {0, 0};

    *left = *right = NULL;
    if (!arr) {
        return;
    }
    for (i = 0; i < n; i++) {
        nj_ref c = nj_array_get_ref(arr, (nj_u4)i);
        nj_s4 p, t;
        int dismiss;
        if (!c) { continue; }
        p = fget(vm, c, NJ_C_COMMAND, "cmdPriority", D_INT);
        t = fget(vm, c, NJ_C_COMMAND, "cmdType", D_INT);
        dismiss = (t == 2 || t == 3 || t == 6 || t == 7);
        if (!best[dismiss] || p < priority[dismiss] ||
            (p == priority[dismiss] && t < type[dismiss])) {
            best[dismiss] = c;
            priority[dismiss] = p;
            type[dismiss] = t;
        }
    }
    *left = best[0] ? best[0] : best[1];
    *right = best[0] ? best[1] : NULL;
    if (*right) {
        return;
    }
    /* With no opposite group, expose the next command on the right. A lone
     * command remains reachable from either key. */
    for (i = 0; i < n; i++) {
        nj_ref c = nj_array_get_ref(arr, (nj_u4)i);
        nj_s4 p, t;
        if (!c || c == *left) { continue; }
        p = fget(vm, c, NJ_C_COMMAND, "cmdPriority", D_INT);
        t = fget(vm, c, NJ_C_COMMAND, "cmdType", D_INT);
        if (!*right || p < priority[0] ||
            (p == priority[0] && t < type[0])) {
            *right = c;
            priority[0] = p;
            type[0] = t;
        }
    }
    if (!*right) { *right = *left; }
}

/* Deliver commandAction(Command, Displayable) to the listener. */
static int command_dispatch(nj_vm *vm, nj_ref displayable, nj_ref command)
{
    nj_ref listener;
    nj_value a[2];

    if (!displayable || !command) {
        return 0;
    }
    listener = rget(vm, displayable, NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL);
    if (!listener) {
        return 0;
    }
    a[0].r = command;
    a[1].r = displayable;
    (void)nj_call(vm, listener, NJ_C_COMMANDLISTENER, "commandAction",
                  "(L" NJ_C_COMMAND ";L" NJ_C_DISPLAYABLE ";)V", a, NULL);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Alert auto-dismiss timer                                            */
/* ------------------------------------------------------------------ */

/*
 * The reference keeps an Alert timeout in a Thread that sleeps for the timeout
 * and then calls doLeftCommand() on the event thread (Alert.java).  There is no
 * thread here: the absolute deadline lives in the Alert ("alDeadline", a
 * modular u32 millisecond stamp, 0 = no timer) and every frame boundary
 * compares it.  Same one-shot timer, same rules:
 *
 *   - setTimeout() itself starts the timer - NOT showing the Alert.  The
 *     reference thread may wake while the Alert is not shown and does nothing
 *     then (`if (isShown())`), so a deadline that has already passed when the
 *     Alert is finally shown is consumed without dismissing it.
 *   - A game CommandListener owns what happens when the timer fires; without
 *     one the built-in listener restores the screen the Alert was shown over
 *     (Mobile.getDisplay().setCurrent(nextScreen)).
 *   - An Alert with two or more game Commands is "forced modal": setTimeout()
 *     neither stores the timeout nor starts a timer.
 */
#define AL_F_DEADLINE "alDeadline"

static nj_s4 alert_now(nj_vm *vm)
{
    return (nj_s4)(nj_u4)nj_now_ms(vm);
}

/* True when the deadline has been reached (modular millisecond compare). */
static int alert_deadline_reached(nj_vm *vm, nj_s4 deadline)
{
    return deadline != 0 &&
           (nj_s4)((nj_u4)alert_now(vm) - (nj_u4)deadline) >= 0;
}

/* Arm the timer, or clear it when timeout is FOREVER (negative). */
static void alert_timer_arm(nj_vm *vm, nj_ref alert, nj_s4 timeout)
{
    nj_s4 at = 0;

    if (timeout > 0) {
        at = (nj_s4)((nj_u4)alert_now(vm) + (nj_u4)timeout);
    }
    fput(vm, alert, NJ_C_ALERT, AL_F_DEADLINE, D_INT, at);
}

/* Drop a deadline that expired while the Alert was not shown. */
static void alert_timer_consume_stale(nj_vm *vm, nj_ref alert)
{
    nj_s4 deadline = fget(vm, alert, NJ_C_ALERT, AL_F_DEADLINE, D_INT);

    if (alert_deadline_reached(vm, deadline)) {
        fput(vm, alert, NJ_C_ALERT, AL_F_DEADLINE, D_INT, 0);
    }
}

/* Fire the timeout of the Alert that is on screen, if it is due. */
static void alert_frame_check(nj_vm *vm)
{
    nj_ref alert;
    nj_ref next;
    nj_ref disp;
    nj_s4 deadline;

    if (!vm || vm->exception) {
        return;
    }
    alert = nj_midp_current(vm);
    if (!alert || !isa(vm, alert, NJ_C_ALERT)) {
        return;
    }
    deadline = fget(vm, alert, NJ_C_ALERT, AL_F_DEADLINE, D_INT);
    if (!alert_deadline_reached(vm, deadline)) {
        return;
    }
    /* One-shot: clear before running the listener, so an exception or a
     * setCurrent() inside the callback cannot fire it twice. */
    fput(vm, alert, NJ_C_ALERT, AL_F_DEADLINE, D_INT, 0);

    if (rget(vm, alert, NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL)) {
        nj_ref left = NULL;
        nj_ref right = NULL;

        /* The reference calls doLeftCommand(); with fewer than three game
         * commands that activates the left command. */
        screen_commands(vm, alert, &left, &right);
        if (left) {
            (void)command_dispatch(vm, alert, left);
        }
        return;
    }
    /* No game listener: the built-in listener restores the previous screen. */
    next = NULL;
    disp = nj_midp_display(vm);
    if (disp) {
        next = rget(vm, disp, NJ_C_DISPLAY, F_DISP_ALERT, D_DISPLAY);
    }
    if (next && next != alert) {
        (void)nj_midp_set_current(vm, next);
    } else {
        nj_midp_repaint(vm);
    }
}

/* Activate the default command, if there is one. */
/*
 * Activate a Canvas's command from a soft key.
 *
 * A Canvas may carry Commands and a CommandListener - it is legal MIDP, and
 * the second third-party game in the corpus does exactly that for its start
 * screen.  Delivering the soft keys to keyPressed() instead leaves the game's
 * own menu unreachable by ANY key, which is what happened: the title screen
 * drew and nothing could get past it.
 *
 * SOFT_LEFT takes the default command.  SOFT_RIGHT takes the SECOND one when
 * there is one, because that is the convention a device with two soft keys
 * uses; when there is only one command, either soft key activates it, because
 * a lone command that no key can reach is strictly worse than one reachable
 * from two.
 */
static int canvas_command_activate(nj_vm *vm, nj_ref d, int key)
{
    int n = 0;
    nj_ref arr = cmd_snapshot(vm, d, &n);
    nj_ref c = NULL;

    if (!arr || n <= 0) {
        return 0;
    }
    if (key == NJ_KEY_SOFT_RIGHT && n > 1) {
        int def = -1;
        (void)cmd_default(vm, d, &def);
        /* The first command that is not the default one. */
        {
            int i;
            for (i = 0; i < n; i++) {
                if (i != def) {
                    c = nj_array_get_ref(arr, (nj_u4)i);
                    break;
                }
            }
        }
    }
    if (!c) {
        c = cmd_default(vm, d, NULL);
    }
    if (!c) {
        return 0;
    }
    return command_dispatch(vm, d, c);
}

static int screen_command_activate(nj_vm *vm, nj_ref displayable, int right_key)
{
    nj_ref left, right;
    screen_commands(vm, displayable, &left, &right);
    return command_dispatch(vm, displayable, right_key ? right : left);
}

/* Deliver itemCommandAction(Command, Item). */
static int item_command_dispatch(nj_vm *vm, nj_ref item, nj_ref command)
{
    nj_ref listener;
    nj_value a[2];

    if (!item || !command) {
        return 0;
    }
    listener = rget(vm, item, NJ_C_ITEM, "itCmdListener", D_ICL);
    if (!listener) {
        return 0;
    }
    a[0].r = command;
    a[1].r = item;
    (void)nj_call(vm, listener, NJ_C_ITEMCOMMANDLISTENER, "commandAction",
                  "(L" NJ_C_COMMAND ";L" NJ_C_ITEM ";)V", a, NULL);
    return 1;
}

/* Notify the ItemStateListener of the enclosing screen, if any. */
static void item_state_changed(nj_vm *vm, nj_ref item)
{
    nj_ref screen;
    nj_ref listener;
    nj_value a[1];

    if (!item) {
        return;
    }
    screen = rget(vm, item, NJ_C_ITEM, "itOwner", D_FORM);
    if (!screen) {
        screen = rget(vm, item, NJ_C_ITEM, "itOwner", NJ_C_DISPLAYABLE);
    }
    if (!screen) {
        return;
    }
    listener = rget(vm, screen, NJ_C_FORM, "fmItemListener", D_ISL);
    if (!listener) {
        return;
    }
    a[0].r = item;
    (void)nj_call(vm, listener, NJ_C_ITEMSTATELISTENER, "itemStateChanged",
                  "(L" NJ_C_ITEM ";)V", a, NULL);
}

/* ================================================================== */
/* Displayable                                                         */
/* ================================================================== */
/*
 * The core takes the receiver explicitly.  A native reads its receiver as
 * args[-1], which only exists for a call the VM made; code that builds a
 * synthetic argument array on the stack must NOT go through the native form,
 * or args[-1] reads off the end of that array.
 */
static void d_init_on(nj_vm *vm, nj_ref self)
{
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, NULL);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TICKER, D_TICKER, NULL);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL, NULL);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_COMMANDS, D_VECTOR, NULL);
    fput(vm, self, NJ_C_DISPLAYABLE, F_D_FULL, D_BOOL, 0);
}

NJFN(d_init)
{
    d_init_on(vm, NJ_THIS(args));
    return NJ_OK;
}

NJFN(d_getTitle)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_TITLE, D_STR);
    return NJ_OK;
}

NJFN(d_setTitle)
{
    nj_ref self = NJ_THIS(args);
    nj_ref t = NJ_ARG_REF(args, 0);
    if (!t) {
        return nj_throw(vm, "java/lang/NullPointerException", "title is null");
    }
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, t);
    return NJ_OK;
}

NJFN(d_getTicker)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_TICKER, D_TICKER);
    return NJ_OK;
}

NJFN(d_setTicker)
{
    rput(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_TICKER, D_TICKER,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

/* Lazily create the command Vector. */
static nj_ref cmd_vector_for(nj_vm *vm, nj_ref displayable)
{
    nj_ref v = cmd_vector(vm, displayable);

    if (v) {
        return v;
    }
    v = nj_object_new(vm, "java/util/Vector");
    if (!v) {
        return NULL;
    }
    if (nj_call_special(vm, v, "java/util/Vector", "<init>", "()V", NULL,
                        NULL) != NJ_OK) {
        return NULL;
    }
    rput(vm, displayable, NJ_C_DISPLAYABLE, F_D_COMMANDS, D_VECTOR, v);
    return v;
}

NJFN(d_addCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);
    nj_ref v;
    nj_value a[1];

    if (!c) {
        return nj_throw(vm, "java/lang/NullPointerException", "command is null");
    }
    v = cmd_vector_for(vm, self);
    if (!v) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    a[0].r = c;
    (void)nj_call(vm, v, "java/util/Vector", "addElement",
                  "(Ljava/lang/Object;)V", a, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(d_removeCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);
    nj_ref v = cmd_vector(vm, self);
    nj_value a[1];

    /* MIDP permits null and absent commands here. Games commonly clear
     * optional commands before building a new editor/displayable. */
    if (!c || !v) {
        return NJ_OK;
    }
    a[0].r = c;
    (void)nj_call(vm, v, "java/util/Vector", "removeElement",
                  "(Ljava/lang/Object;)Z", a, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(d_setCommandListener)
{
    rput(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(d_getCommandListener)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL);
    return NJ_OK;
}

/*
 * Displayable.getWidth()/getHeight() report the display area.  Before the
 * displayable has been shown the per-canvas fields are still zero; report the
 * screen size instead (what FreeJ2ME and most phones do) so constructors that
 * read the size work.  One corpus title (生化危机之恶化_8448) creates
 * Image(width, height) from this value in its Canvas constructor and stayed
 * black for ever when it got 0.
 */
static int displayable_width(nj_vm *vm, nj_ref self)
{
    if (isa(vm, self, NJ_C_CANVAS)) {
        int w = fget(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT);
        if (w > 0) {
            return w;
        }
    }
    {
        nj_surface *scr = nj_midp_screen(vm);
        if (scr) {
            if (isa(vm, self, NJ_C_CANVAS)) {
                fput(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT, scr->width);
                fput(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT, scr->height);
            }
            return scr->width;
        }
    }
    return 0;
}

static int displayable_height(nj_vm *vm, nj_ref self)
{
    if (isa(vm, self, NJ_C_CANVAS)) {
        int h = fget(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT);
        if (h > 0) {
            return h;
        }
    }
    {
        nj_surface *scr = nj_midp_screen(vm);
        if (scr) {
            if (isa(vm, self, NJ_C_CANVAS)) {
                fput(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT, scr->width);
                fput(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT, scr->height);
            }
            return scr->height;
        }
    }
    return 0;
}

NJFN(d_getWidth)
{
    ret->i = displayable_width(vm, NJ_THIS(args));
    return NJ_OK;
}

NJFN(d_getHeight)
{
    ret->i = displayable_height(vm, NJ_THIS(args));
    return NJ_OK;
}

NJFN(d_isShown)
{
    nj_ref self = NJ_THIS(args);
    nj_ref cur = nj_midp_current(vm);

    if (!cur || cur != self) {
        ret->i = 0;
        return NJ_OK;
    }
    if (vm->port != NULL && vm->port->async_show && isa(vm, self, NJ_C_CANVAS)) {
        /*
         * Handset event-thread semantics: a Canvas is shown only after the
         * show event has been delivered, not the instant setCurrent() returns.
         * Loading code commonly polls isShown() and takes a different startup
         * branch until it flips (TheMummy_K700F initialises its world from
         * there).  The queue is delivered at the title's next yield point by
         * nj_midp_deliver_show(): serviceRepaints()/repaint() inside a loader
         * loop, a frame entry, or the first paint.
         */
        ret->i = fget(vm, self, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL) ? 1 : 0;
        return NJ_OK;
    }
    /* This runtime has one foreground Display and no obscuring system screen.
     * Current-screen identity therefore determines isShown(), including before
     * the first paint delivers showNotify(). F_C_VISIBLE tracks that callback
     * separately: using it here made startup wrappers resume an application a
     * second time immediately after setCurrent(), before its loader finished. */
    ret->i = 1;
    return NJ_OK;
}

NJFN(d_setFullScreenMode)
{
    nj_ref self = NJ_THIS(args);
    nj_ref cur = nj_midp_current(vm);
    nj_s4 on = NJ_ARG_INT(args, 0) ? 1 : 0;

    if (cur == self && isa(vm, self, NJ_C_CANVAS) &&
        (fget(vm, self, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL) != 0) &&
        (fget(vm, self, NJ_C_DISPLAYABLE, F_D_FULL, D_BOOL) != on)) {
        /*
         * The specification allows (but does not require) an
         * IllegalStateException when a *visible* Displayable changes its
         * full-screen mode.  Titles written for real handsets switch the mode
         * from their paint()/run() loop and treat the exception as fatal for
         * that frame - The Sims 3 Winter Edition then painted pure black for
         * every frame while throwing once per paint.  Applying the change and
         * scheduling a repaint matches the phones these games were written
         * for; the showNotify-before-first-paint ordering that 开心农场 needs
         * is unaffected because the mode change from a constructor still
         * happens while F_C_VISIBLE is 0.
         */
        fput(vm, self, NJ_C_DISPLAYABLE, F_D_FULL, D_BOOL, on);
        if (isa(vm, self, NJ_C_GAMECANVAS)) {
            fput(vm, self, NJ_C_GAMECANVAS, F_GC_FULL, D_BOOL, on);
        }
        nj_midp_repaint(vm);
        return NJ_OK;
    }
    fput(vm, self, NJ_C_DISPLAYABLE, F_D_FULL, D_BOOL, on);
    if (isa(vm, self, NJ_C_GAMECANVAS)) {
        fput(vm, self, NJ_C_GAMECANVAS, F_GC_FULL, D_BOOL, on);
    }
    return NJ_OK;
}

NJFN(d_isFullScreenMode)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, F_D_FULL, D_BOOL) ? 1 : 0;
    return NJ_OK;
}

NJFN(d_sizeChanged)
{
    nj_ref self = NJ_THIS(args);
    nj_ref cur = nj_midp_current(vm);

    if (cur == self) {
        nj_midp_repaint(vm);
    }
    return NJ_OK;
}

NJFN(d_getKeyName)
{
    nj_s4 code = NJ_ARG_INT(args, 0);
    const char *name = NULL;
    char buf[8];

    switch ((int)code) {
    case -1: name = "UP"; break;
    case -2: name = "DOWN"; break;
    case -3: name = "LEFT"; break;
    case -4: name = "RIGHT"; break;
    case -5: name = "SELECT"; break;
    case -6: name = "SOFTKEY1"; break;
    case -7: name = "SOFTKEY2"; break;
    case -21: name = vm->motorola_softkeys ? "SOFTKEY1" : "SOFTKEY3"; break;
    case -22: if (vm->motorola_softkeys) { name = "SOFTKEY2"; } break;
    case 42: name = "*"; break;
    case 35: name = "#"; break;
    default:
        if (code >= 48 && code <= 57) {
            buf[0] = (char)code;
            buf[1] = '\0';
            name = buf;
        } else if (code > 0) {
            name = "KEY";
        }
        break;
    }
    if (!name) {
        /*
         * The specification says a key code the device does not define is
         * rejected with IllegalArgumentException, but real handsets answer a
         * placeholder instead and ports rely on that: 愤怒的小鸟-高清版_2353
         * and 宇宙战机_10521 ask about their own vendor key codes (-10,
         * -100..-104) when building their help screens, and 825 such calls
         * used to abort the calling method.  The reference implementation
         * returns "-" for the same question, so the placeholder is the
         * compatible answer; a code we do not know is never a crash.
         */
        name = "-";
    }
    ret->r = nj_string_new(vm, name);
    return ret->r ? NJ_OK : nj_throw_oom(vm);
}

/* ================================================================== */
/* Canvas                                                              */
/* ================================================================== */
/*
 * Map between the port's NJ_KEY_* codes (the nj_key enum in nj_port.h, which
 * is what a port puts in nj_event.key and what --keys parses) and the MIDP key
 * codes used by MIDP widgets. Canvas callbacks additionally apply the selected
 * handset's soft-key convention after command dispatch in nj_midp_key().
 */
static int nj_key_to_midp(int key)
{
    switch (key) {
    case NJ_KEY_0: case NJ_KEY_1: case NJ_KEY_2: case NJ_KEY_3:
    case NJ_KEY_4: case NJ_KEY_5: case NJ_KEY_6: case NJ_KEY_7:
    case NJ_KEY_8: case NJ_KEY_9:
        return 48 + (key - NJ_KEY_0);
    case NJ_KEY_STAR:  return NJ_MIDP_KEY_STAR;
    case NJ_KEY_POUND: return NJ_MIDP_KEY_POUND;
    case NJ_KEY_UP:    return NJ_MIDP_KEY_UP;
    case NJ_KEY_DOWN:  return NJ_MIDP_KEY_DOWN;
    case NJ_KEY_LEFT:  return NJ_MIDP_KEY_LEFT;
    case NJ_KEY_RIGHT: return NJ_MIDP_KEY_RIGHT;
    case NJ_KEY_FIRE:  return NJ_MIDP_KEY_FIRE;
    case NJ_KEY_SOFT_LEFT:  return NJ_MIDP_KEY_SOFT1;
    case NJ_KEY_SOFT_RIGHT: return NJ_MIDP_KEY_SOFT2;
    case NJ_KEY_CLEAR:      return NJ_MIDP_KEY_CLEAR;
    case NJ_KEY_GAME_A: return NJ_MIDP_KEY_GAME_A;
    case NJ_KEY_GAME_B: return NJ_MIDP_KEY_GAME_B;
    case NJ_KEY_GAME_C: return NJ_MIDP_KEY_GAME_C;
    case NJ_KEY_GAME_D: return NJ_MIDP_KEY_GAME_D;
    /*
     * Volume, for a pad key that carries one.  The MIDlet is told the code the
     * platform's own volume key would have had, which is the only sensible
     * answer for a key MIDP itself never had.
     */
    case NJ_KEY_VOLUP:   return NJ_MIDP_KEY_VOLUP;
    case NJ_KEY_VOLDOWN: return NJ_MIDP_KEY_VOLDOWN;
    default: return 0;
    }
}

/*
 * Map a MIDP key code to the *game action* constant Canvas.getGameAction()
 * returns: UP=1, LEFT=2, RIGHT=5, DOWN=6, FIRE=8, GAME_A..GAME_D=9..12.
 * These are a different namespace from the NJ_GAME_* key-state bits that
 * GameCanvas.getKeyStates() reports - confusing the two makes every game read
 * "UP" as 2, so they are kept in separate functions on purpose.
 */
static int midp_game_action(nj_s4 code)
{
    switch ((int)code) {
    case NJ_MIDP_KEY_UP:    return 1;    /* Canvas.UP     */
    case NJ_MIDP_KEY_LEFT:  return 2;    /* Canvas.LEFT   */
    case NJ_MIDP_KEY_RIGHT: return 5;    /* Canvas.RIGHT  */
    case NJ_MIDP_KEY_DOWN:  return 6;    /* Canvas.DOWN   */
    case NJ_MIDP_KEY_FIRE:  return 8;    /* Canvas.FIRE   */
    case NJ_MIDP_KEY_GAME_A: return 9;
    case NJ_MIDP_KEY_GAME_B: return 10;
    case NJ_MIDP_KEY_GAME_C: return 11;
    case NJ_MIDP_KEY_GAME_D: return 12;
    case NJ_MIDP_KEY_NUM2: return 1;    /* KEY_NUM2 -> UP    */
    case NJ_MIDP_KEY_NUM8: return 6;    /* KEY_NUM8 -> DOWN  */
    case NJ_MIDP_KEY_NUM4: return 2;    /* KEY_NUM4 -> LEFT  */
    case NJ_MIDP_KEY_NUM6: return 5;    /* KEY_NUM6 -> RIGHT */
    case NJ_MIDP_KEY_NUM5: return 8;    /* KEY_NUM5 -> FIRE  */
    default: return 0;
    }
}

/* The key-state bit (GameCanvas.getKeyStates namespace) for a MIDP key code. */
static int midp_key_state_bit(nj_s4 code)
{
    switch ((int)code) {
    case NJ_MIDP_KEY_UP:    return NJ_GAME_UP;
    case NJ_MIDP_KEY_DOWN:  return NJ_GAME_DOWN;
    case NJ_MIDP_KEY_LEFT:  return NJ_GAME_LEFT;
    case NJ_MIDP_KEY_RIGHT: return NJ_GAME_RIGHT;
    case NJ_MIDP_KEY_FIRE:  return NJ_GAME_FIRE;
    case NJ_MIDP_KEY_GAME_A: return NJ_GAME_A;
    case NJ_MIDP_KEY_GAME_B: return NJ_GAME_B;
    case NJ_MIDP_KEY_GAME_C: return NJ_GAME_C;
    case NJ_MIDP_KEY_GAME_D: return NJ_GAME_D;
    case NJ_MIDP_KEY_NUM2: return NJ_GAME_UP;
    case NJ_MIDP_KEY_NUM8: return NJ_GAME_DOWN;
    case NJ_MIDP_KEY_NUM4: return NJ_GAME_LEFT;
    case NJ_MIDP_KEY_NUM6: return NJ_GAME_RIGHT;
    case NJ_MIDP_KEY_NUM5: return NJ_GAME_FIRE;
    default: return 0;
    }
}

static int game_action_to_key(int action)
{
    switch (action) {
    case 1:  return NJ_MIDP_KEY_UP;
    case 6:  return NJ_MIDP_KEY_DOWN;
    case 2:  return NJ_MIDP_KEY_LEFT;
    case 5:  return NJ_MIDP_KEY_RIGHT;
    case 8:  return NJ_MIDP_KEY_FIRE;
    case 9:  return NJ_MIDP_KEY_GAME_A;
    case 10: return NJ_MIDP_KEY_GAME_B;
    case 11: return NJ_MIDP_KEY_GAME_C;
    case 12: return NJ_MIDP_KEY_GAME_D;
    default:            return 0;
    }
}

/* Make sure cBuffer is an Image of exactly w x h and hand it back. */
static nj_ref canvas_ensure_buffer(nj_vm *vm, nj_ref canvas, int w, int h)
{
    nj_ref buf = rget(vm, canvas, NJ_C_CANVAS, F_C_BUFFER, D_IMAGE);
    int bw = 0, bh = 0;

    fput(vm, canvas, NJ_C_CANVAS, F_C_WIDTH, D_INT, w);
    fput(vm, canvas, NJ_C_CANVAS, F_C_HEIGHT, D_INT, h);
    if (buf && img_dims(vm, buf, &bw, &bh) && bw == w && bh == h) {
        return buf;
    }
    buf = img_alloc(vm, w, h, 0);
    if (!buf) {
        return NULL;
    }
    rput(vm, canvas, NJ_C_CANVAS, F_C_BUFFER, D_IMAGE, buf);
    return buf;
}

NJFN(c_init)
{
    nj_ref self = NJ_THIS(args);

    (void)d_init(vm, th, args, ret);
    rput(vm, self, NJ_C_CANVAS, F_C_BUFFER, D_IMAGE, NULL);
    fput(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT, 0);
    fput(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT, 0);
    fput(vm, self, NJ_C_CANVAS, F_C_KEYS, D_INT, 0);
    fput(vm, self, NJ_C_CANVAS, NJ_F_C_HELD, D_INT, 0);
    fput(vm, self, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL, 0);
    fput(vm, self, NJ_C_CANVAS, F_C_PRESSED, D_BOOL, 0);
    return vm->exception ? NJ_ERR : NJ_OK;
}

/*
 * Canvas.showNotify()/hideNotify()/drawNotify() are plain hooks a subclass may
 * override; the default implementations do nothing.  They must be callable, so
 * they are bound rather than left to a missing native.
 */
NJFN(c_visibility_notify)
{
    NJ_UNUSED(args);
    NJ_UNUSED(ret);
    return NJ_OK;
}

/* The default input callbacks do nothing, which is what MIDP specifies. */
NJFN(canvas_noop_i)  { (void)args; (void)ret; return NJ_OK; }
NJFN(canvas_noop_ii) { (void)args; (void)ret; return NJ_OK; }

NJFN(c_getWidth)
{
    nj_ref self = NJ_THIS(args);
    if (fget(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT) <= 0) {
        nj_surface *s = nj_midp_screen(vm);
        if (s) {
            fput(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT, s->width);
            fput(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT, s->height);
        }
    }
    ret->i = fget(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT);
    return NJ_OK;
}

NJFN(c_getHeight)
{
    nj_ref self = NJ_THIS(args);
    if (fget(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT) <= 0) {
        nj_surface *s = nj_midp_screen(vm);
        if (s) {
            fput(vm, self, NJ_C_CANVAS, F_C_WIDTH, D_INT, s->width);
            fput(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT, s->height);
        }
    }
    ret->i = fget(vm, self, NJ_C_CANVAS, F_C_HEIGHT, D_INT);
    return NJ_OK;
}

NJFN(c_isDoubleBuffered)
{
    ret->i = 1;
    return NJ_OK;
}

NJFN(c_hasPointerEvents)
{
    ret->i = (vm->midp_flags & NJ_MIDP_HAS_POINTER) ? 1 : 0;
    return NJ_OK;
}

NJFN(c_hasPointerMotionEvents)
{
    ret->i = (vm->midp_flags & NJ_MIDP_HAS_POINTER) ? 1 : 0;
    return NJ_OK;
}

NJFN(c_hasRepeatEvents)
{
    ret->i = 0;
    return NJ_OK;
}

NJFN(c_getGameAction)
{
    ret->i = midp_game_action(NJ_ARG_INT(args, 0));
    return NJ_OK;
}

NJFN(c_getKeyCode)
{
    ret->i = game_action_to_key(NJ_ARG_INT(args, 0));
    return NJ_OK;
}

NJFN(c_getKeyName)
{
    return d_getKeyName(vm, th, args, ret);
}

/*
 * A Canvas that publishes paint state in a field, calls repaint() and then
 * spins until paint() clears the field cannot make progress here: the spin
 * runs inside the input callback and, with the frame deferred to the next loop
 * turn, the frame hook never regains control.  TombRaiderMIDlet.u(I)V does
 * exactly this:  a_.repaint();  do { } while (ar[0] != null);   with paint()
 * clearing ar[0].  Handsets that ship that title deliver the paint before the
 * callback returns, so do the same: when a repaint is requested from inside a
 * UI callback, paint before returning to the title.  in_paint keeps a paint()
 * that repaints from recursing.
 */
static void c_paint_now(nj_vm *vm)
{
    /*
     * TimerTask.run() is a UI callback for painting purposes even though it
     * now executes as ordinary Java on the timer helper thread: titles such
     * as TombRaiderMIDlet repaint() from a task and then spin until paint()
     * publishes a field, so the frame has to be delivered inline here.  The
     * per-thread flag keeps that behaviour scoped to the executing callback
     * without making every thread's repaint() paint synchronously.
     */
    int in_cb = (vm->in_callback != 0u) ||
                (vm->cur != NULL && vm->cur->in_timer_cb != 0u);
    if (!in_cb || vm->in_paint != 0u || !vm->repaint_pending) {
        return;
    }
    vm->in_paint = 1u;
    (void)nj_midp_paint(vm);
    vm->in_paint = 0u;
}
NJFN(c_repaint)
{
    nj_ref self = NJ_THIS(args);
    nj_ref cur = nj_midp_current(vm);
    nj_s4 x = NJ_ARG_INT(args, 0);
    nj_s4 y = NJ_ARG_INT(args, 1);
    nj_s4 w = NJ_ARG_INT(args, 2);
    nj_s4 h = NJ_ARG_INT(args, 3);

    /*
     * MIDP clips the requested rectangle to the Canvas and does nothing when
     * the result is empty - it does NOT reject a negative width or height.
     * Games rely on that: a sprite that has moved off the left edge produces a
     * negative x, and a computed width can go negative on the frame it leaves.
     * Throwing here fails a game that is behaving correctly, and it fails it in
     * startApp(), where the developer has no idea which call is at fault.
     *
     * x/y are unused because this runtime repaints the whole displayable every
     * frame rather than tracking damage rectangles; the clipping below is what
     * makes the semantics right, not the tracking.
     */
    NJ_UNUSED(x);
    NJ_UNUSED(y);
    if (w <= 0 || h <= 0) {
        return NJ_OK;   /* empty region: no repaint is requested */
    }
    if (cur != self) {
        /* MIDP silently ignores repaint() on a Displayable that is not shown;
         * it must NOT become visible as a side effect. */
        return NJ_OK;
    }
    nj_midp_repaint(vm);
    /*
     * With async show semantics the first paint must not run inside
     * setCurrent(): it would deliver showNotify() before the title ever got a
     * chance to observe "not shown", which is the state its loader handshake
     * is written against.  The frame pump paints from the queued request
     * instead.  Synchronous hosts keep the historical immediate paint.
     */
    if (vm->port == NULL || !vm->port->async_show) {
        c_paint_now(vm);
    }
    return NJ_OK;
}

NJFN(c_repaint_all)
{

    /*
     * Canvas.repaint() with no arguments asks for the WHOLE canvas.  It must
     * not be routed through the four-argument form: that one reads x/y/w/h out
     * of the native argument slots, and repaint() has no arguments, so it was
     * reading whatever the caller's frame happened to hold - typically zeros,
     * and a width or height of zero means "empty region, no repaint is
     * requested".  The pending request was then never set, so the matching
     * serviceRepaints() had nothing to service.
     *
     * That is not a harmless no-op.  The common MIDP idiom is to publish the
     * paint state in a field, repaint, force the paint with serviceRepaints()
     * and clear the field afterwards:
     *
     *     f = state; repaint(); serviceRepaints(); f = 0;
     *
     * With no repaint pending, serviceRepaints() returned immediately, the
     * field was cleared, and the runner's own per-frame paint then found the
     * cleared field and drew nothing: a title that rendered its map from
     * paint() stayed black for the whole run while the runtime reported a
     * paint for every frame (仙魔飞行棋_417's mobile/k.e(I)V).
     */
    nj_ref self = NJ_THIS(args);
    nj_ref cur = nj_midp_current(vm);

    NJ_UNUSED(th);
    NJ_UNUSED(ret);
    if (cur != self) {
        /* MIDP silently ignores repaint() on a Displayable that is not shown,
         * and it must NOT become visible as a side effect. */
        return NJ_OK;
    }
    nj_midp_repaint(vm);
    c_paint_now(vm);
    return NJ_OK;
}

NJFN(c_serviceRepaints)
{
    /*
     * A loader loop that yields through repaint()/serviceRepaints() is the
     * handset event-thread yield point: deliver a queued show event here, so
     * the loop observes isShown() flip without needing the frame pump.
     */
    nj_midp_deliver_show(vm);

    /*
     * MIDP: "serviceRepaints() forces any pending repaints to be serviced ...
     * it blocks until all pending repaint requests have been processed."
     *
     * This has to be synchronous, and the reason is not theoretical.  The
     * common MIDlet idiom is
     *
     *     visible = true; repaint(); serviceRepaints(); visible = false;
     *
     * with paint() starting `if (!visible) return;`.  When this was a no-op,
     * the runner's per-frame paint arrived after `visible` was already false,
     * so paint() returned at its first instruction: the runtime reported a
     * paint for every frame while the application made no Graphics call at
     * all.  One title sat at zero drawn pixels for its whole run that way.
     *
     * Painting here also presents, which is what the caller asked for.  The
     * guard keeps a callSerially() runnable drained inside the paint from
     * re-entering it.
     *
     * Only the first serviceRepaints() of a frame may paint.  A title whose
     * own loop is `repaint(); serviceRepaints();` with no sleep - 扫雷行动
     * (game-188) overrides flushGraphics() that way and spins - would
     * otherwise paint 586 times per frame (one bytecode quantum), 0.4fps,
     * corpus timeout.  The frame hook already presents exactly once per
     * frame, so a second paint before it cannot be seen; FreeJ2ME coalesces
     * the same way (repaint() stacks into needsRepaint, serviceRepaints()
     * waits for the frame-driven paint).  repaint_pending stays set for the
     * next frame's paint instead of being burned here.
     */
    /*
     * A paint is in flight on another thread.  MIDP: serviceRepaints() blocks
     * until the pending repaints have been serviced, and that blocking is
     * observable: a worker that publishes state, calls repaint() then
     * serviceRepaints() and only afterwards undoes the publication relies on
     * paint() running while the state is published.  Returning immediately
     * let the whole window fit inside the worker's bytecode quantum and the
     * frame paint never saw it - 明星制造梦工厂_11048 spins in paint()'s
     * `while (new) {}` forever.  The in-flight paint is atomic, so the worker
     * parks; nj_midp_paint() wakes it when the paint completes.
     */
    if (vm->paint_active && vm->paint_owner != th) {
        if (nj_vm_thread_wait_paint(vm, th)) {
            return NJ_ERR_TIMEOUT;
        }
    }
    if (vm->repaint_pending && !vm->in_paint) {
        if (!vm->painted_in_frame) {
            vm->in_paint = 1u;
            (void)nj_midp_paint(vm);
            vm->in_paint = 0u;
        } else {
            /* Keep the request, but do not overwrite the application's later
             * drawing at this frame's end. A queued UI event still requires
             * its repaint before presentation and callback delivery. */
            vm->repaint_pending = NJ_MIDP_REPAINT_COALESCED;
            /*
             * This thread forced a second paint inside the frame it already
             * painted in: it is a repaint-paced loop (`repaint();
             * serviceRepaints(); step();` with no sleep) rather than a title
             * that forces one publish.  Remember it and park it for the rest
             * of the frame from now on - a loop like that was written to
             * advance one step per display frame, and with the inline paint
             * alone it gets one extra step per frame, doubling its own frame
             * rate on top of the display's.  A sleep-paced title never reaches
             * this branch (one forced paint per frame at most), so it keeps
             * the sub-frame serviceRepaints() latency the midp idiom relies
             * on for `state = 1; repaint(); serviceRepaints(); state = 0;`.
             */
            th->repaint_paced = 1u;
        }
    }
    /*
     * A title whose own loop is `repaint(); serviceRepaints(); step();` with
     * no sleep relies on the handset blocking until the display has serviced
     * each frame: 魂斗罗_5652 does that from its game thread and, with an
     * immediately returning serviceRepaints(), ran ~700k redundant loop
     * iterations per display frame (1.46M native calls and 16M bytecodes per
     * frame, 12.9fps).  Once the request has been folded into the frame paint
     * (the branch above), park a scheduler-owned thread until the frame pump
     * ends the frame; the loop then runs one step per frame, which is the
     * cadence the title is written for.  The MIDlet main thread is excluded:
     * it can be inside startApp() before any frame loop exists, so parking it
     * would deadlock.  A UI callback has already had its paint delivered by
     * c_paint_now(), and a thread inside paint() must not park again.
     */
    if (vm->in_frame != 0u && th != nj_thread_main(vm) &&
        vm->in_callback == 0u && vm->in_paint == 0u &&
        (th->repaint_paced || th->in_timer_cb != 0u ||
         vm->repaint_pending != 0u) &&
        vm->npace_waiters < 4u && nj_vm_thread_wait_frame(vm, th)) {
        return NJ_ERR_TIMEOUT;
    }
    return NJ_OK;
}

NJFN(c_setFullScreenMode)
{
    return d_setFullScreenMode(vm, th, args, ret);
}

/* ================================================================== */
/* The built-in widget renderer                                        */
/* ================================================================== */
/*
 * A MIDlet that never draws anything itself still has to see its Form, List,
 * TextBox and Alert: those screens are the device's UI, not the game's.  This
 * section renders them with the nj_gfx primitives.
 *
 * Legibility beats beauty: a title bar, a scrollable content area, a selection
 * highlight, soft-key command labels and a ticker.  Everything is laid out
 * from the font metrics, so it adapts to any screen size.
 */
#define UI_PAD      3
#define UI_BAR_H    20
#define UI_ROW_GAP  2
#define UI_ITEM_H   18

/* Palette. */
#define UI_BG       0xFFF0F0F0u
#define UI_TEXT     0xFF000000u
#define UI_DIM      0xFF606060u
#define UI_TITLE_BG 0xFF305080u
#define UI_TITLE_FG 0xFFFFFFFFu
#define UI_SEL_BG   0xFF3060C0u
#define UI_SEL_FG   0xFFFFFFFFu
#define UI_BORDER   0xFF808080u
#define UI_SOFT_BG  0xFFD0D0D0u
#define UI_GAUGE_BG 0xFFFFFFFFu
#define UI_GAUGE_FG 0xFF2050A0u
#define UI_ALERT_BG 0xFFFFF0C0u

/* The per-frame UI state: what the content area scrolls to and which font
 * metrics it is using.  A stack local, never a global. */
typedef struct ui_frame {
    int scroll;      /* first visible content line/row */
    int content_y;   /* device y of the top of the content area */
    int content_h;   /* height of the content area */
    int row_h;       /* one text row */
    int small_h;     /* one small-text row */
    int content_w;
    nj_ref font;
    nj_ref small;
} ui_frame;

/*
 * Draw one line of UI text.  The rasterizer clips natively, so long strings
 * simply run under the next widget rather than corrupting the frame; callers
 * pass the width they reserved.
 */
/*
 * Draw a Java string, WRAPPING it at maxw.
 *
 * This used to take maxw and ignore it - the text was not clipped at the panel
 * edge, it was drawn straight past it, which is why a real game's error Alert
 * showed "java.lang.Except..." and stopped.  MIDP wraps.
 *
 * Every built-in renderer goes through here (Alert, Form, List, TextBox), so
 * the wrap belongs here too rather than in each of them.
 *
 * The break is at the last space that fits, falling back to a hard break inside
 * a word that is longer than the line - a URL or a class name has no spaces, and
 * running it off the edge is the behaviour being fixed.
 */
/* A NULL Graphics measures exactly the same line breaks used for drawing. */
static int ui_text(nj_vm *vm, nj_gfx *g, nj_ref font, nj_ref s, int x, int y,
                   int maxw)
{
    const nj_u2 *ch;
    const nj_font *f = g ? g->font : nj_midp_font_for(vm, font);
    int len, i, start = 0, last_space = -1, w = 0, cy = y;
    nj_s8 lines = 1;
    if (!s || !f || f->height <= 0) return 0;
    ch = nj_string_chars(s);
    len = (int)nj_string_len(s);
    if (!ch || len <= 0) return 0;
    for (i = 0; i < len; i++) {
        int newline = ch[i] == '\n' || ch[i] == '\r';
        int cw = newline ? 0 : nj_font_char_width(f, ch[i]);
        if (newline) {
            if (g && i > start)
                nj_gfx_draw_text(g, ch+start, i-start, x, cy, NJ_ANCHOR_LEFT|NJ_ANCHOR_TOP);
            if (ch[i] == '\r' && i+1 < len && ch[i+1] == '\n') ++i;
            start = i+1; last_space = -1; w = 0; ++lines;
            cy = cy > 0x7fffffff-f->height ? 0x7fffffff : cy+f->height;
            continue;
        }
        if (ch[i] == ' ') last_space = i;
        if (maxw > 0 && (nj_s8)w+cw > maxw && i > start) {
            int brk = last_space > start ? last_space : i;
            if (g) nj_gfx_draw_text(g, ch+start, brk-start, x, cy, NJ_ANCHOR_LEFT|NJ_ANCHOR_TOP);
            start = ch[brk] == ' ' ? brk+1 : brk;
            i = start-1; last_space = -1; w = 0; ++lines;
            cy = cy > 0x7fffffff-f->height ? 0x7fffffff : cy+f->height;
            continue;
        }
        w += cw;
    }
    if (g && start < len)
        nj_gfx_draw_text(g, ch+start, len-start, x, cy, NJ_ANCHOR_LEFT|NJ_ANCHOR_TOP);
    return lines*f->height > 0x7fffffff ? 0x7fffffff : (int)(lines*f->height);
}

/* Standard "row" background: a highlight when selected. */
static void ui_row_bg(nj_gfx *g, int x, int y, int w, int h, int selected)
{
    nj_gfx_set_color(g, selected ? UI_SEL_BG : UI_BG);
    nj_gfx_fill_rect(g, x, y, w, h);
}

static void ui_row_text(nj_vm *vm, nj_gfx *g, nj_ref font, nj_ref s, int x,
                        int y, int maxw, int selected)
{
    nj_gfx_set_color(g, selected ? UI_SEL_FG : UI_TEXT);
    ui_text(vm, g, font, s, x, y, maxw);
}

/* ------------------------------------------------------------------ */
/* Items                                                               */
/* ------------------------------------------------------------------ */
/*
 * Measure an Item.  Items answer through an abstract njHeight()/njText()
 * method pair, so a widget the game defines itself renders through the same
 * path as the built-in ones and a missing override raises
 * AbstractMethodError instead of drawing nothing.
 */
static nj_ref item_text(nj_vm *vm, nj_ref item);

static int item_measure(nj_vm *vm, nj_ref item, const ui_frame *uf, int avail)
{
    nj_value a[1];
    nj_s4 h;

    if (!item) {
        return 0;
    }
    a[0].i = avail;
    h = nj_call_int(vm, item, NJ_C_ITEM, "njHeight", "(I)I", a);
    if (vm->exception) {
        nj_clear_exception(vm);
        return UI_ITEM_H;
    }
    if (isa(vm, item, NJ_C_STRINGITEM)) {
        int text_h = ui_text(vm, NULL, uf->font, item_text(vm, item), 0, 0, avail);
        if (text_h > h) h = text_h;
    } else if (isa(vm, item, NJ_C_IMAGEITEM)) {
        nj_image image;
        nj_ref ref = rget(vm, item, NJ_C_ITEM, "itImage", D_IMAGE);
        if (ref && nj_midp_image_view(vm, ref, &image) && image.height > h) h = image.height;
    }
    {
        nj_s4 preferred = fget(vm, item, NJ_C_ITEM, "itPrefH", D_INT);
        if (preferred > h) h = preferred;
    }
    if (h < 0) {
        h = 0;
    }
    if (h > 0) {
        nj_ref label = rget(vm, item, NJ_C_ITEM, "itLabel", D_STR);
        if (label && nj_string_len(label) > 0u) {
            int label_h = ui_text(vm, NULL, uf->small, label, 0, 0, avail);
            if (label_h < uf->small_h) label_h = uf->small_h;
            h = (nj_s8)h+label_h > 0x7fffffff ? 0x7fffffff : h+label_h;
        }
    }
    return (int)h;
}

/* The text an Item currently shows, or NULL. */
static nj_ref item_text(nj_vm *vm, nj_ref item)
{
    nj_ref s;

    if (!item) {
        return NULL;
    }
    s = nj_call_ref(vm, item, NJ_C_ITEM, "njText", "()Ljava/lang/String;", NULL);
    if (vm->exception) {
        nj_clear_exception(vm);
        return NULL;
    }
    return s;
}

/*
 * The default Item renderer: a label in small type, then the item's text, or
 * its bitmap if it has one.  Used for every Item whose class does not override
 * njDraw().
 */
static void item_draw_default(nj_vm *vm, nj_gfx *g, nj_ref item, const ui_frame *uf,
                              int x, int y, int w, int selected)
{
    nj_ref label = rget(vm, item, NJ_C_ITEM, "itLabel", D_STR);
    int ty = y;
    nj_ref img = rget(vm, item, NJ_C_ITEM, "itImage", D_IMAGE);

    if (label && nj_string_len(label) > 0u) {
        nj_gfx_set_color(g, selected ? UI_SEL_FG : UI_DIM);
        int label_h = ui_text(vm, g, uf->small, label, x, ty, w);
        ty += label_h > uf->small_h ? label_h : uf->small_h;
    }
    if (img) {
        nj_image view;
        if (nj_midp_image_view(vm, img, &view)) {
            nj_gfx_draw_image(g, &view, x, ty, 0, 0, view.width, view.height);
            ty += view.height;
        }
        return;
    }
    ui_row_text(vm, g, uf->font, item_text(vm, item), x, ty, w, selected);
}

/*
 * Render one Item and return the height it consumed.  A class may override
 * njDraw(Graphics, int, int, int, boolean) -> int; the default implementation
 * below handles every built-in widget through the abstract njText()/njHeight()
 * contract, while a CustomItem paints itself (see customitem_render).
 */
static int customitem_render(nj_vm *vm, nj_gfx *g, nj_ref item,
                             const ui_frame *uf, int x, int y, int w,
                             int selected);

static int item_draw(nj_vm *vm, nj_gfx *g, nj_ref item, const ui_frame *uf,
                     int x, int y, int w, int selected)
{
    int h;

    if (!item) {
        return 0;
    }
    if (isa(vm, item, NJ_C_CUSTOMITEM)) {
        return customitem_render(vm, g, item, uf, x, y, w, selected);
    }
    h = item_measure(vm, item, uf, w);
    item_draw_default(vm, g, item, uf, x, y, w, selected);
    return (h > 0) ? h : UI_ITEM_H;
}

/* Defined with DateField, used by the Form key handler above it. */
static nj_s8 df_millis(nj_vm *vm, nj_ref self);
static void df_set_millis(nj_vm *vm, nj_ref self, nj_s8 t);

/* ------------------------------------------------------------------ */
/* Screen chrome                                                       */
/* ------------------------------------------------------------------ */
static void ui_title(nj_vm *vm, nj_gfx *g, nj_ref title, int w, int scroll)
{
    int x = UI_PAD;

    nj_gfx_set_color(g, UI_TITLE_BG);
    nj_gfx_fill_rect(g, 0, 0, w, UI_BAR_H);
    nj_gfx_set_color(g, UI_TITLE_FG);
    if (title && nj_string_len(title) > 0u) {
        ui_text(vm, g, NULL, title, x, (UI_BAR_H - 11) / 2 + 1, w - 2 * UI_PAD);
    }
    (void)scroll;
}

/* A soft-key bar: the commands the user can reach, with their labels. */
static void ui_softkeys(nj_vm *vm, nj_gfx *g, nj_ref displayable, int w,
                        const ui_frame *uf)
{
    nj_ref commands[2];
    int col;
    int y = g->surf->height - UI_BAR_H;
    screen_commands(vm, displayable, &commands[0], &commands[1]);
    if (commands[0] == commands[1]) { commands[1] = NULL; }

    nj_gfx_set_color(g, UI_SOFT_BG);
    nj_gfx_fill_rect(g, 0, y, w, UI_BAR_H);
    nj_gfx_set_color(g, UI_BORDER);
    nj_gfx_line(g, 0, y, w - 1, y);
    for (col = 0; col < 2; col++) {
        nj_ref c = commands[col];
        nj_ref label;
        int lw;
        int x;

        if (!c) {
            continue;
        }
        label = rget(vm, c, NJ_C_COMMAND, "cmdLabel", D_STR);
        if (!label) {
            continue;
        }
        lw = text_width(vm, uf->small, label);
        if (lw > w / 2 - 4) {
            continue;
        }
        x = (col == 0) ? UI_PAD : (w - UI_PAD - lw);
        nj_gfx_set_color(g, UI_TEXT);
        text_draw(g, label, x, y + (UI_BAR_H - uf->small_h) / 2 + 1,
                  NJ_ANCHOR_LEFT | NJ_ANCHOR_TOP);
    }
}

/* The ticker: a marquee strip the game can set on any screen. */
static void ui_ticker(nj_vm *vm, nj_gfx *g, nj_ref ticker, int w, int y,
                      int *phase)
{
    nj_ref s = rget(vm, ticker, NJ_C_TICKER, "tkString", D_STR);
    int tw;

    if (!s || nj_string_len(s) == 0u) {
        return;
    }
    nj_gfx_set_color(g, UI_DIM);
    nj_gfx_fill_rect(g, 0, y, w, 13);
    tw = text_width(vm, NULL, s);
    if (tw <= w - 2 * UI_PAD) {
        nj_gfx_set_color(g, UI_TEXT);
        text_draw(g, s, UI_PAD, y + 1, NJ_ANCHOR_LEFT | NJ_ANCHOR_TOP);
        return;
    }
    /* Scrolling marquee: the phase advances one pixel per frame. */
    *phase = (*phase + 1) % (tw + 8);
    nj_gfx_set_color(g, UI_TEXT);
    text_draw(g, s, UI_PAD + w - *phase, y + 1, NJ_ANCHOR_LEFT | NJ_ANCHOR_TOP);
}

/* ------------------------------------------------------------------ */
/* Form / List / TextBox                                               */
/* ------------------------------------------------------------------ */
/*
 * A Form is an Item[] plus a count.  The renderer walks it from the current
 * scroll offset, drawing until the content area is full and reporting the
 * total height so the caller knows whether a scroll bar is needed.
 */
static int form_line_height(nj_vm *vm, nj_ref item, const ui_frame *uf)
{
    int h;

    if (!item) {
        return 0;
    }
    h = item_measure(vm, item, uf, uf->content_w);
    if (h <= 0) {
        h = UI_ITEM_H;
    }
    return h > 0x7fffffff-UI_ROW_GAP ? 0x7fffffff : h+UI_ROW_GAP;
}

typedef struct { int total, top, bottom, focus; } form_metrics;

static form_metrics form_layout(nj_vm *vm, nj_ref form, ui_frame *uf, int reveal)
{
    form_metrics m = {0, 0, 0, 0};
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, form, NJ_C_FORM, "fmCount", D_INT);
    int maxscroll;
    if (items && n > (nj_s4)items->length) n = (nj_s4)items->length;
    if (!items || n <= 0) {
        uf->scroll = 0;
        fput(vm, form, NJ_C_FORM, "fmScroll", D_INT, 0);
        return m;
    }
    m.focus = fget(vm, form, NJ_C_FORM, "fmIndex", D_INT);
    if (m.focus < 0) m.focus = 0;
    if (m.focus >= n) m.focus = n-1;
    fput(vm, form, NJ_C_FORM, "fmIndex", D_INT, m.focus);
    for (nj_s4 i = 0; i < n; ++i) {
        int h = form_line_height(vm, nj_array_get_ref(items, (nj_u4)i), uf);
        int end = (nj_s8)m.total+h > 0x7fffffff ? 0x7fffffff : m.total+h;
        if (i == m.focus) { m.top = m.total; m.bottom = end; }
        m.total = end;
    }
    maxscroll = m.total > uf->content_h ? m.total-uf->content_h : 0;
    uf->scroll = fget(vm, form, NJ_C_FORM, "fmScroll", D_INT);
    if (uf->scroll < 0) uf->scroll = 0;
    if (uf->scroll > maxscroll) uf->scroll = maxscroll;
    if (reveal && uf->content_h > 0) {
        if (m.bottom-m.top <= uf->content_h) {
            if (m.top < uf->scroll) uf->scroll = m.top;
            if (m.bottom > uf->scroll+uf->content_h) uf->scroll = m.bottom-uf->content_h;
        } else if (m.bottom <= uf->scroll || m.top >= uf->scroll+uf->content_h) {
            uf->scroll = m.top;
        }
        if (uf->scroll > maxscroll) uf->scroll = maxscroll;
    }
    fput(vm, form, NJ_C_FORM, "fmScroll", D_INT, uf->scroll);
    return m;
}

static void form_render(nj_vm *vm, nj_gfx *g, nj_ref form, ui_frame *uf,
                        int focus)
{
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, form, NJ_C_FORM, "fmCount", D_INT);
    nj_s4 i;
    form_metrics metrics = form_layout(vm, form, uf, 1);
    nj_s8 y = (nj_s8)uf->content_y-uf->scroll;
    int bottom = uf->content_y+uf->content_h;
    int total = metrics.total;
    int maxscroll = total > uf->content_h ? total-uf->content_h : 0;
    int oldx = g->clip_x, oldy = g->clip_y, oldw = g->clip_w, oldh = g->clip_h;
    if (!items || n <= 0) {
        nj_gfx_set_color(g, UI_DIM);
        {
            nj_ref empty = nj_string_new(vm, "(empty)");
            if (empty) {
                ui_text(vm, g, uf->small, empty, UI_PAD, y, g->surf->width);
            }
        }
        return;
    }
    nj_gfx_set_clip(g, 0, uf->content_y, g->surf->width, uf->content_h);
    for (i = 0; i < n && (nj_u4)i < items->length; i++) {
        nj_ref it = nj_array_get_ref(items, (nj_u4)i);
        int h = form_line_height(vm, it, uf);
        int sel = (focus && (int)i == metrics.focus);
        if (y + h < uf->content_y) {
            y += h;
            continue;
        }
        if (y >= bottom) {
            break;
        }
        if (sel) {
            ui_row_bg(g, 0, (int)y, g->surf->width, h - UI_ROW_GAP, 1);
        }
        (void)item_draw(vm, g, it, uf, UI_PAD, (int)y, g->surf->width - 2 * UI_PAD,
                        sel);
        y += h;
    }
    /* Scroll indicator: a 2px bar on the right when the content overflows. */
    if (maxscroll > 0) {
        int track = uf->content_h;
        int thumb = (int)((nj_s8)track*track/total);
        if (thumb < 2) thumb = track < 2 ? track : 2;
        int pos = (int)((nj_s8)uf->scroll*(track-thumb)/maxscroll);
        nj_gfx_set_color(g, UI_BORDER);
        nj_gfx_fill_rect(g, g->surf->width - 2, uf->content_y + pos, 2, thumb);
    }
    g->clip_x = oldx; g->clip_y = oldy; g->clip_w = oldw; g->clip_h = oldh;
}

/*
 * A List is a screen of its own (it is not a Form in MIDP 2.0), so it has its
 * own renderer: rows of strings with an optional image, the selected one
 * highlighted, and - in IMPLICIT mode - a "Select" soft key.
 */
static void list_render(nj_vm *vm, nj_gfx *g, nj_ref list, ui_frame *uf)
{
    nj_ref strs = rget(vm, list, NJ_C_LIST, "lsStrings", D_STRARR);
    nj_ref imgs = rget(vm, list, NJ_C_LIST, "lsImages", D_IMGARR);
    nj_s4 n = fget(vm, list, NJ_C_LIST, "lsCount", D_INT);
    nj_s4 sel = fget(vm, list, NJ_C_LIST, "lsIndex", D_INT);
    nj_s4 i;
    int y = uf->content_y;
    int bottom = uf->content_y + uf->content_h;
    int row = uf->row_h + UI_ROW_GAP;
    int maxrows = uf->content_h / (row > 0 ? row : 1);
    int maxscroll = (int)n - maxrows;

    if (maxscroll < 0) {
        maxscroll = 0;
    }
    uf->scroll = (int)sel - maxrows / 2;
    if (uf->scroll > maxscroll) { uf->scroll = maxscroll; }
    if (uf->scroll < 0) { uf->scroll = 0; }

    if (!strs || n <= 0) {
        nj_gfx_set_color(g, UI_DIM);
        {
            nj_ref empty = nj_string_new(vm, "(empty list)");
            if (empty) {
                ui_text(vm, g, uf->small, empty, UI_PAD, y, g->surf->width);
            }
        }
        return;
    }
    for (i = (nj_s4)uf->scroll; i < n; i++) {
        int sy = y + (int)(i - uf->scroll) * row;
        int is_sel = (i == sel);
        int tx = UI_PAD;
        nj_ref s;

        if (sy + row > bottom) {
            break;
        }
        if ((nj_u4)i >= strs->length) {
            break;
        }
        s = nj_array_get_ref(strs, (nj_u4)i);
        ui_row_bg(g, 0, sy, g->surf->width, row - UI_ROW_GAP, is_sel);
        if (imgs && (nj_u4)i < imgs->length) {
            nj_ref im = nj_array_get_ref(imgs, (nj_u4)i);
            nj_image view;
            if (im && nj_midp_image_view(vm, im, &view)) {
                nj_gfx_draw_image(g, &view, tx, sy + 1, 0, 0, view.width,
                                  view.height);
                tx += view.width + 2;
            }
        }
        ui_row_text(vm, g, uf->font, s, tx, sy + 1,
                    g->surf->width - tx - UI_PAD, is_sel);
    }
}

static void textbox_render(nj_vm *vm, nj_gfx *g, nj_ref tb, ui_frame *uf)
{
    nj_ref s = rget(vm, tb, NJ_C_TEXTBOX, "tbText", D_STR);
    int cx = UI_PAD;
    int cy = uf->content_y;

    if (s) {
        nj_gfx_set_color(g, UI_TEXT);
        ui_text(vm, g, uf->font, s, cx, cy + 1, g->surf->width - 2 * UI_PAD);
    }
    /* A caret makes it obvious the screen is editable. */
    {
        int w = s ? text_width(vm, uf->font, s) : 0;
        if (w > g->surf->width - 2 * UI_PAD) {
            w = g->surf->width - 2 * UI_PAD;
        }
        nj_gfx_set_color(g, UI_TEXT);
        nj_gfx_fill_rect(g, cx + w + 1, cy + 1, 1, uf->row_h);
    }
}

static void alert_render(nj_vm *vm, nj_gfx *g, nj_ref alert, ui_frame *uf)
{
    nj_ref s = rget(vm, alert, NJ_C_ALERT, F_AL_STRING, D_STR);
    nj_ref img = rget(vm, alert, NJ_C_ALERT, F_AL_IMAGE, D_IMAGE);
    nj_s4 type = 0;
    nj_ref tobj = rget(vm, alert, NJ_C_ALERT, F_AL_TYPE,
                       "Ljavax/microedition/lcdui/AlertType;");
    int y = uf->content_y;

    if (tobj) {
        type = fget(vm, tobj, NJ_C_ALERTTYPE, "atType", D_INT);
    }
    nj_gfx_set_color(g, UI_ALERT_BG);
    nj_gfx_fill_rect(g, 0, uf->content_y - uf->small_h, g->surf->width,
                     uf->content_h + uf->small_h);
    nj_gfx_set_color(g, UI_BORDER);
    nj_gfx_rect(g, 0, uf->content_y - uf->small_h, g->surf->width,
                uf->content_h + uf->small_h);
    /* The alert kind is part of the message the user sees. */
    {
        const char *kind = "INFO";
        switch ((int)type) {
        case 1: kind = "WARNING"; break;
        case 2: kind = "ERROR"; break;
        case 3: kind = "ALARM"; break;
        case 4: kind = "CONFIRMATION"; break;
        default: break;
        }
        nj_gfx_set_color(g, UI_DIM);
        {
            nj_ref ks = nj_string_new(vm, kind);
            if (ks) {
                ui_text(vm, g, uf->small, ks, UI_PAD, y, g->surf->width);
            }
        }
        y += uf->small_h + 1;
    }
    if (img) {
        nj_image view;
        if (nj_midp_image_view(vm, img, &view)) {
            nj_gfx_draw_image(g, &view, UI_PAD, y, 0, 0, view.width, view.height);
            y += view.height + 2;
        }
    }
    if (s) {
        nj_gfx_set_color(g, UI_TEXT);
        ui_text(vm, g, uf->font, s, UI_PAD, y, g->surf->width - 2 * UI_PAD);
    }
    /* The timeout is shown so a test (and a user) can see it counts down. */
    {
        nj_s4 t = fget(vm, alert, NJ_C_ALERT, F_AL_TIMEOUT, D_INT);
        nj_ref ts;
        char buf[32];
        int n = 0;
        buf[n++] = '-';
        buf[n++] = '>';
        buf[n++] = ' ';
        if (t < 0) {
            buf[n++] = 'i'; buf[n++] = 'n'; buf[n++] = 'f';
        } else {
            nj_s4 v = t;
            char tmp[16];
            int k = 0;
            if (v == 0) { tmp[k++] = '0'; }
            while (v > 0 && k < 15) { tmp[k++] = (char)('0' + (v % 10)); v /= 10; }
            while (k > 0) { buf[n++] = tmp[--k]; }
            buf[n++] = 'm'; buf[n++] = 's';
        }
        buf[n] = '\0';
        ts = nj_string_new(vm, buf);
        if (ts) {
            nj_gfx_set_color(g, UI_DIM);
            ui_text(vm, g, uf->small, ts, UI_PAD,
                    uf->content_y + uf->content_h - uf->small_h, g->surf->width);
        }
    }
}

/* ------------------------------------------------------------------ */
/* The frame                                                           */
/* ------------------------------------------------------------------ */
static void ui_setup(nj_vm *vm, nj_gfx *g, nj_ref displayable, ui_frame *uf)
{
    nj_ref ticker = rget(vm, displayable, NJ_C_DISPLAYABLE, F_D_TICKER,
                         D_TICKER);
    const nj_font *f = nj_midp_font_for(vm, NULL);
    int top = UI_BAR_H;
    int bottom = g->surf->height - UI_BAR_H;

    uf->scroll = 0;
    uf->content_w = g->surf->width > 2*UI_PAD ? g->surf->width-2*UI_PAD : 0;
    uf->font = NULL;
    uf->small = NULL;
    uf->row_h = f ? f->height + 2 : 12;
    uf->small_h = f ? (f->height > 4 ? f->height - 2 : f->height) : 9;
    if (ticker) {
        top += 13;
    }
    uf->content_y = top + 1;
    uf->content_h = bottom - top - 2;
    if (uf->content_h < 0) {
        uf->content_h = 0;
    }
    (void)displayable;
}

/* Render any non-Canvas Displayable into the current surface. */
static void displayable_render(nj_vm *vm, nj_gfx *g, nj_ref d)
{
    ui_frame uf;
    nj_ref title = rget(vm, d, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR);
    nj_ref ticker = rget(vm, d, NJ_C_DISPLAYABLE, F_D_TICKER, D_TICKER);

    if (vm->port) {
        g->fill_rect = vm->port->gfx_fill_rect;
        g->fill_ud = vm->port->ud;
    }
    ui_setup(vm, g, d, &uf);
    nj_gfx_set_color(g, UI_BG);
    nj_gfx_fill_rect(g, 0, 0, g->surf->width, g->surf->height);

    if (isa(vm, d, NJ_C_ALERT)) {
        alert_render(vm, g, d, &uf);
    } else if (isa(vm, d, NJ_C_LIST)) {
        list_render(vm, g, d, &uf);
    } else if (isa(vm, d, NJ_C_TEXTBOX)) {
        textbox_render(vm, g, d, &uf);
    } else if (isa(vm, d, NJ_C_FORM)) {
        form_render(vm, g, d, &uf, 1);
    } else {
        nj_gfx_set_color(g, UI_DIM);
        {
            nj_ref msg = nj_string_new(vm, "(unsupported screen)");
            if (msg) {
                ui_text(vm, g, uf.small, msg, UI_PAD, uf.content_y,
                        g->surf->width);
            }
        }
    }
    if (ticker) {
        int phase = fget(vm, ticker, NJ_C_TICKER, "tkPhase", D_INT);
        ui_ticker(vm, g, ticker, g->surf->width, UI_BAR_H, &phase);
        fput(vm, ticker, NJ_C_TICKER, "tkPhase", D_INT, phase);
    }
    ui_title(vm, g, title, g->surf->width, 0);
    ui_softkeys(vm, g, d, g->surf->width, &uf);
}

/* ================================================================== */
/* Input dispatch into the built-in widget screens                     */
/* ================================================================== */
/*
 * Every branch below returns 1 when it consumed the event.  These drive the
 * built-in UI only: a Canvas sees its events through its own methods, and the
 * built-in screens are the fallback the runner (and a test) uses to poke a
 * Form, List, TextBox or Alert.
 */
static int ui_is_up(int action)
{
    return (action == NJ_MIDP_KEY_UP || action == NJ_GAME_UP) ? 1 : 0;
}

static int ui_is_down(int action)
{
    return (action == NJ_MIDP_KEY_DOWN || action == NJ_GAME_DOWN) ? 1 : 0;
}

static int ui_is_fire(int action)
{
    return (action == NJ_MIDP_KEY_FIRE || action == NJ_GAME_FIRE) ? 1 : 0;
}

static int form_move(nj_vm *vm, nj_ref form, int delta)
{
    nj_surface *surface = nj_midp_screen(vm);
    nj_gfx g;
    ui_frame uf;
    form_metrics m;
    nj_s4 n = fget(vm, form, NJ_C_FORM, "fmCount", D_INT);
    int next, step, previous;
    if (!surface || n <= 0) return 0;
    nj_midp_gfx_init(vm, &g, surface);
    ui_setup(vm, &g, form, &uf);
    m = form_layout(vm, form, &uf, 1);
    step = uf.content_h/2;
    if (step < uf.row_h) step = uf.row_h;
    if (uf.content_h > 0 && delta > 0 && m.bottom > uf.scroll+uf.content_h) {
        int limit = m.bottom-uf.content_h;
        uf.scroll = (nj_s8)uf.scroll+step > limit ? limit : uf.scroll+step;
    } else if (uf.content_h > 0 && delta < 0 && m.top < uf.scroll) {
        uf.scroll = uf.scroll-step < m.top ? m.top : uf.scroll-step;
    } else {
        previous = m.focus;
        next = m.focus+delta;
        if (next < 0) next = 0;
        if (next >= n) next = n-1;
        fput(vm, form, NJ_C_FORM, "fmIndex", D_INT, next);
        m = form_layout(vm, form, &uf, 1);
        if (m.focus != previous && m.bottom-m.top > uf.content_h)
            uf.scroll = delta > 0 ? m.top : m.bottom-uf.content_h;
    }
    fput(vm, form, NJ_C_FORM, "fmScroll", D_INT, uf.scroll);
    nj_midp_repaint(vm);
    return 1;
}

static int screen_move(nj_vm *vm, nj_ref d, int delta)
{
    if (isa(vm, d, NJ_C_LIST)) {
        nj_s4 n = fget(vm, d, NJ_C_LIST, "lsCount", D_INT);
        nj_s4 i = fget(vm, d, NJ_C_LIST, "lsIndex", D_INT);
        if (n <= 0) {
            return 0;
        }
        i += delta;
        if (i < 0) { i = 0; }
        if (i >= n) { i = n - 1; }
        fput(vm, d, NJ_C_LIST, "lsIndex", D_INT, i);
        nj_midp_repaint(vm);
        return 1;
    }
    if (isa(vm, d, NJ_C_FORM)) return form_move(vm, d, delta);
    return 0;
}

/* Move the value of the item that currently has the Form's focus. */
static int form_item_key(nj_vm *vm, nj_ref form, int delta)
{
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 idx = fget(vm, form, NJ_C_FORM, "fmIndex", D_INT);
    nj_ref it;

    if (!items || idx < 0 || (nj_u4)idx >= items->length) {
        return 0;
    }
    it = nj_array_get_ref(items, (nj_u4)idx);
    if (!it) {
        return 0;
    }
    if (isa(vm, it, NJ_C_CHOICEGROUP)) {
        nj_s4 n = fget(vm, it, NJ_C_CHOICEGROUP, "cgCount", D_INT);
        nj_s4 sel = fget(vm, it, NJ_C_CHOICEGROUP, "cgIndex", D_INT);
        if (n <= 0) {
            return 0;
        }
        sel += delta;
        if (sel < 0) { sel = 0; }
        if (sel >= n) { sel = n - 1; }
        fput(vm, it, NJ_C_CHOICEGROUP, "cgIndex", D_INT, sel);
        nj_midp_repaint(vm);
        return 1;
    }
    if (isa(vm, it, NJ_C_GAUGE)) {
        if (!fget(vm, it, NJ_C_GAUGE, "gaInteractive", D_BOOL)) return 0;
        nj_s4 v = fget(vm, it, NJ_C_GAUGE, "gaValue", D_INT);
        nj_s4 max = fget(vm, it, NJ_C_GAUGE, "gaMax", D_INT);
        v += delta * 5;
        if (v < 0) { v = 0; }
        if (v > max) { v = max; }
        fput(vm, it, NJ_C_GAUGE, "gaValue", D_INT, v);
        item_state_changed(vm, it);
        nj_midp_repaint(vm);
        return 1;
    }
    if (isa(vm, it, NJ_C_TEXTFIELD)) {
        /* Up/down traverses Form items. Native editor left/right owns the
         * caret; trapping traversal here made a focused field inescapable. */
        return 0;
    }
    if (isa(vm, it, NJ_C_DATEFIELD)) {
        nj_s8 t = df_millis(vm, it);
        nj_s4 mode = fget(vm, it, NJ_C_DATEFIELD, "dfMode", D_INT);
        nj_s8 step = (mode == 2) ? 60000 : (nj_s8)86400000;   /* TIME vs DATE */
        t += (nj_s8)delta * step;
        df_set_millis(vm, it, t);
        item_state_changed(vm, it);
        nj_midp_repaint(vm);
        return 1;
    }
    return 0;
}

/* Activate the item that currently has the Form's focus. */
static int form_item_activate(nj_vm *vm, nj_ref form)
{
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 idx = fget(vm, form, NJ_C_FORM, "fmIndex", D_INT);
    nj_ref it;

    if (!items || idx < 0 || (nj_u4)idx >= items->length) {
        return 0;
    }
    it = nj_array_get_ref(items, (nj_u4)idx);
    if (!it) {
        return 0;
    }
    if (isa(vm, it, NJ_C_CHOICEGROUP)) {
        nj_s4 sel = fget(vm, it, NJ_C_CHOICEGROUP, "cgIndex", D_INT);
        nj_s4 mode = fget(vm, it, NJ_C_CHOICEGROUP, "cgType", D_INT);
        (void)mode;
        if (sel >= 0) {
            /* Toggle the element under the cursor (MULTIPLE) or select it
             * exclusively (EXCLUSIVE / IMPLICIT). */
            nj_field *fa = fld(vm, NJ_C_CHOICEGROUP, "cgSelected", "[Z", 0);
            nj_ref arr = fa ? nj_field_read_ref(vm, it, fa) : NULL;
            nj_s4 mode2 = fget(vm, it, NJ_C_CHOICEGROUP, "cgType", D_INT);
            if (arr && (nj_u4)sel < arr->length) {
                if (mode2 == 1 || mode2 == NJ_CHOICE_POPUP) {
                    nj_u4 k;
                    for (k = 0u; k < arr->length; k++) {
                        arr->u.bytes[k] = 0;
                    }
                    arr->u.bytes[sel] = 1;
                } else {
                    arr->u.bytes[sel] = (nj_u1)(arr->u.bytes[sel] ? 0 : 1);
                }
            }
            item_state_changed(vm, it);
            nj_midp_repaint(vm);
            return 1;
        }
    }
    if (isa(vm, it, NJ_C_GAUGE)) {
        /* An interactive gauge ignores a plain activation. */
        return 0;
    }
    /* Anything else may carry its own default command. */
    {
        nj_ref c = rget(vm, it, NJ_C_ITEM, "itDefaultCmd", D_CMD);
        if (c) {
            return item_command_dispatch(vm, it, c);
        }
    }
    return 0;
}

/*
 * The Item that currently owns the Form's focus.  CustomItem is the only Item
 * with a keyboard contract, so key dispatch asks for this before the built-in
 * navigation consumes the event.
 */
static nj_ref form_focused_item(nj_vm *vm, nj_ref form)
{
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 idx = fget(vm, form, NJ_C_FORM, "fmIndex", D_INT);

    if (!items || idx < 0 || (nj_u4)idx >= items->length) {
        return NULL;
    }
    return nj_array_get_ref(items, (nj_u4)idx);
}

/* Call keyPressed/keyReleased/keyRepeated on the focused CustomItem. */
static int form_customitem_key(nj_vm *vm, nj_ref form, const char *method,
                               int code)
{
    nj_ref it = form_focused_item(vm, form);
    nj_value a[1];

    if (!it || !isa(vm, it, NJ_C_CUSTOMITEM)) {
        return 0;
    }
    a[0].i = code;
    (void)nj_call(vm, it, NJ_C_CUSTOMITEM, method, "(I)V", a, NULL);
    return 1;
}

static int screen_activate(nj_vm *vm, nj_ref d)
{
    if (isa(vm, d, NJ_C_LIST)) {
        /* For an IMPLICIT List the select action is the List's own command. */
        nj_ref sel = rgets(vm, NJ_C_LIST, "SELECT_COMMAND", D_CMD);
        nj_ref listener = rget(vm, d, NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL);
        if (sel && listener) {
            return command_dispatch(vm, d, sel);
        }
        return 0;
    }
    if (isa(vm, d, NJ_C_FORM)) {
        if (form_item_activate(vm, d)) {
            return 1;
        }
    }
    if (isa(vm, d, NJ_C_ALERT)) {
        /* Dismissing an Alert returns to the screen that raised it. */
        nj_ref sel = rgets(vm, NJ_C_ALERT, "DISMISS_COMMAND", D_CMD);
        nj_ref listener = rget(vm, d, NJ_C_DISPLAYABLE, F_D_LISTENER, D_CL);
        if (sel && listener) {
            return command_dispatch(vm, d, sel);
        }
        return 0;
    }
    return screen_command_activate(vm, d, 0);
}

/*
 * Deliver a key to the current non-Canvas Displayable.  Returns 1 when the
 * screen consumed it.
 */
static int text_editor_key(nj_vm *vm, nj_ref d, int action);

static int displayable_key(nj_vm *vm, nj_ref d, int action, int down)
{
    if (!d) {
        return 0;
    }
    /*
     * A focused CustomItem owns the keyboard for the keys the built-in Form
     * does not need itself: FIRE and the other non-navigation keys.  UP/DOWN
     * still move the Form's focus and the soft keys still reach the screen
     * Commands, so a game item can never lock the user out of a form.
     */
    if (!down) {
        if (!ui_is_up(action) && !ui_is_down(action) &&
            action != NJ_MIDP_KEY_SOFT1 && action != NJ_MIDP_KEY_SOFT2 &&
            isa(vm, d, NJ_C_FORM) &&
            form_customitem_key(vm, d, "keyReleased", action)) {
            return 1;
        }
        return 0;   /* the built-in widgets act on key-down */
    }
    /* A focused TextBox/TextField owns the editing keys, as on the reference
     * runtime.  Keys the editor does not take (soft keys and the rest) still
     * reach the Commands below. */
    if (text_editor_key(vm, d, action)) {
        return 1;
    }
    if (!ui_is_up(action) && !ui_is_down(action) &&
        action != NJ_MIDP_KEY_SOFT1 && action != NJ_MIDP_KEY_SOFT2 &&
        isa(vm, d, NJ_C_FORM) &&
        form_customitem_key(vm, d, "keyPressed", action)) {
        return 1;
    }
    if (ui_is_up(action)) {
        if (isa(vm, d, NJ_C_FORM)) {
            if (form_item_key(vm, d, -1)) {
                return 1;
            }
        }
        return screen_move(vm, d, -1);
    }
    if (ui_is_down(action)) {
        if (isa(vm, d, NJ_C_FORM)) {
            if (form_item_key(vm, d, 1)) {
                return 1;
            }
        }
        return screen_move(vm, d, 1);
    }
    if (ui_is_fire(action)) {
        return screen_activate(vm, d);
    }
    if (action == NJ_MIDP_KEY_SOFT1 || action == NJ_MIDP_KEY_SOFT2) {
        if (screen_command_activate(vm, d, action == NJ_MIDP_KEY_SOFT2)) {
            return 1;
        }
        /* Preserve selection/dismissal for implicit Lists and Alerts that
         * have no explicit command assigned to this key. */
        return screen_activate(vm, d);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Canvas event delivery                                               */
/* ------------------------------------------------------------------ */
/*
 * The Canvas event methods are ABSTRACT on Canvas, exactly as MIDP requires:
 * a subclass that forgets to override paint() must fail loudly instead of
 * leaving a blank screen.
 *
 * nj_call() runs the resolved method directly, so an abstract method with no
 * implementation would surface as UnsatisfiedLinkError (there is no native to
 * bind).  The receiver's own vtable is therefore checked first: if the method
 * that would run is still abstract, that is an AbstractMethodError, which is
 * what a device reports and what the MIDlet can actually catch.
 */
static int canvas_call_abstract(nj_vm *vm, nj_ref canvas, const char *name,
                                const char *desc, nj_value *a, int *why)
{
    nj_method *m;
    nj_status st;

    if (why) {
        *why = 0;
    }
    if (!canvas || !canvas->cls) {
        if (why) { *why = 1; }
        return 0;
    }
    m = nj_method_lookup(canvas->cls, name, desc);
    if (m && !m->code && (m->flags & NJ_ACC_ABSTRACT) != 0u) {
        (void)nj_throw(vm, "java/lang/AbstractMethodError", name);
        if (why) { *why = 2; }
        return 0;
    }
    st = nj_call(vm, canvas, NJ_C_CANVAS, name, desc, a, NULL);
    if (why) {
        *why = (st == NJ_OK) ? 0 : (int)st;
    }
    return st == NJ_OK;
}

static int canvas_call(nj_vm *vm, nj_ref canvas, const char *name, int argc,
                       nj_value *a)
{
    const char *desc;

    switch (argc) {
    case 1:  desc = "(I)V"; break;
    case 2:  desc = "(II)V"; break;
    case 0:  desc = "()V"; break;
    default: return 0;
    }
    return canvas_call_abstract(vm, canvas, name, desc, a, NULL);
}

/* paint() takes a Graphics, so it needs its own descriptor. */
static int canvas_call_paint(nj_vm *vm, nj_ref canvas, nj_ref g, int *why)
{
    nj_value a[1];
    a[0].r = g;
    int local = 0;
    int ok = canvas_call_abstract(vm, canvas, "paint",
                                  "(L" NJ_C_GRAPHICS ";)V", a, &local);
    if (why) {
        *why = local;
    }
    return ok;
}

/*
 * Run the MIDlet's paint() with its Graphics rooted.
 *
 * paint() is Java: it allocates, so a collection can happen inside it.  The
 * only reference to this Graphics is a C local in the caller, which the
 * collector cannot see, so without a root it frees the object - and the
 * title's own `aload_1; invokevirtual drawImage` then dispatches on the freed
 * block.  That was a SIGSEGV inside nj_method_lookup on a receiver reported as
 * "idx=-1 super=(nil) mcount=1 flags=0": not one of this VM's classes.
 *
 * src/core/nj_internal.h states the rule this call site was breaking.
 */
static int canvas_visible(nj_vm *vm, nj_ref canvas);

/*
 * Paint the canvas with its Graphics rooted - and with showNotify()/
 * sizeChanged() inside the root too.
 *
 * Both halves are Java and both allocate, and the Graphics exists only in the
 * caller's C local.  Rooting around paint() alone was not enough and did not
 * fix anything: showNotify() runs first and the collection it triggers freed
 * the Graphics before paint() was reached, so a title's own
 * `aload_1; invokevirtual drawImage` dispatched on the freed block - SIGSEGV
 * inside nj_method_lookup on a receiver that was not one of this VM's classes
 * (idx=-1, super=nil).  It looked like a bad class table; it was a live
 * reference nobody was holding.
 */
static int canvas_call_paint_rooted(nj_vm *vm, nj_ref canvas, nj_ref g,
                                    int *why)
{
    nj_u4 mark = nj_root_mark(vm);
    int ok;

    g = nj_root(vm, g);
    (void)canvas_visible(vm, canvas);
    ok = canvas_call_paint(vm, canvas, g, why);
    nj_root_release(vm, mark);
    return ok;
}

/* Deliver sizeChanged(w, h) once for a given screen size.
 *
 * The first delivery historically happened lazily from canvas_visible() on the
 * first paint, i.e. after startApp() had returned and after any game thread it
 * started was running.  NeonRunner stores its boot renderer into `a` on the
 * game thread and its sizeChanged(240, 320) restores `a` from a not-yet-set
 * backup: delivering the size after that store destroyed the renderer and the
 * title painted a null-pointer exception forever.  A real handset shows the
 * Canvas (and runs sizeChanged) while the MIDlet thread is still inside
 * startApp()/setCurrent(), before the game thread's run() body gets going, so
 * deliver the first size from nj_midp_set_current() and remember which size
 * was delivered.  Resizes still go through canvas_visible() on the frame that
 * paints at the new size.
 */
static int canvas_deliver_size(nj_vm *vm, nj_ref canvas)
{
    nj_surface *scr = nj_midp_screen(vm);
    int w, h;

    if (!scr) {
        return 1;
    }
    w = fget(vm, canvas, NJ_C_CANVAS, F_C_SIZEW, D_INT);
    h = fget(vm, canvas, NJ_C_CANVAS, F_C_SIZEH, D_INT);
    if (w == scr->width && h == scr->height) {
        return 1;
    }
    {
        nj_value a[2];
        a[0].i = scr->width;
        a[1].i = scr->height;
        (void)canvas_call(vm, canvas, "sizeChanged", 2, a);
        if (vm->exception) {
            return 0;
        }
    }
    fput(vm, canvas, NJ_C_CANVAS, F_C_SIZEW, D_INT, scr->width);
    fput(vm, canvas, NJ_C_CANVAS, F_C_SIZEH, D_INT, scr->height);
    return 1;
}

static int canvas_visible(nj_vm *vm, nj_ref canvas)
{
    /*
     * sizeChanged(w, h) first, then showNotify() - the order MIDP specifies.
     *
     * This was never called at all, and a game that computes its layout there
     * drew nothing: Game15MIDlet's paint() uses offsetX/offsetY/cellSize, all
     * set in sizeChanged(), so every grid line was drawn at (0,0) and the whole
     * puzzle came out as one black dot in the corner.
     *
     * The first sizeChanged() is normally delivered from nj_midp_set_current()
     * (see canvas_deliver_size()); this call covers the case where the screen
     * changed size while the canvas was showing, and the fallback when the
     * synchronous delivery was interrupted by a title exception.
     */
    if (isa(vm, canvas, NJ_C_CANVAS) && !canvas_deliver_size(vm, canvas)) {
        return 0;
    }
    if (!fget(vm, canvas, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL)) {
        (void)canvas_call(vm, canvas, "showNotify", 0, NULL);
        fput(vm, canvas, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL, 1);
        if (vm->exception) {
            return 0;
        }
    }
    if (!fget(vm, canvas, NJ_C_CANVAS, F_C_PRESSED, D_BOOL)) {
        (void)canvas_call(vm, canvas, "drawNotify", 0, NULL);
        fput(vm, canvas, NJ_C_CANVAS, F_C_PRESSED, D_BOOL, 1);
    }
    return 1;
}

void nj_midp_deliver_show(nj_vm *vm)
{
    nj_ref d;

    if (!vm || !vm->show_pending) {
        return;
    }
    d = nj_midp_current(vm);
    vm->show_pending = 0u;
    vm->show_ref = 0;
    if (!d) {
        return;
    }
    /*
     * Deliver the event now, from whatever yield point noticed it.  A handset
     * event thread does this between two bytecode quanta of the MIDlet: the
     * loader loop sees isShown() false for its first iterations and true once
     * it yields through repaint()/serviceRepaints().  A Canvas gets the full
     * showNotify()/drawNotify() pair (canvas_visible() also delivers a pending
     * sizeChanged()); other Displayables have no show callbacks in MIDP and
     * only their shown state changes, so nothing else is needed.
     */
    if (isa(vm, d, NJ_C_CANVAS)) {
        if (!canvas_visible(vm, d) && vm->exception) {
            nj_clear_exception(vm);
        }
    }
}

/*
 * Keep the sticky key bitmap in step: GameCanvas.getKeyStates() reads it.
 *
 * Keep two bitmaps: current holds and presses latched since the last poll.
 * A release clears only the held bitmap; getKeyStates() consumes only the
 * latch. A quick tap remains visible once, and a hold survives every poll. */

static void canvas_keys_update(nj_vm *vm, nj_ref canvas, int code, int down)
{
    int mask;

    nj_s4 held;

    if (!canvas) {
        return;
    }
    mask = midp_key_state_bit(code);
    if (mask == 0) {
        return;
    }
    held = fget(vm, canvas, NJ_C_CANVAS, NJ_F_C_HELD, D_INT);
    fput(vm, canvas, NJ_C_CANVAS, NJ_F_C_HELD, D_INT,
         down ? held | mask : held & ~mask);
    if (down) {
        nj_s4 keys = fget(vm, canvas, NJ_C_CANVAS, F_C_KEYS, D_INT);
        fput(vm, canvas, NJ_C_CANVAS, F_C_KEYS, D_INT, keys | mask);
    }
}

/*
 * The character a key code stands for.
 *
 * MIDP's keypad is twelve keys, so the characters it can produce are the ten
 * digits, '*' and '#'; every other key has none.  A port that knows what the
 * user actually typed passes that in instead (see nj_midp_key_char).
 */
static int midp_key_char(int code)
{
    if (code >= 48 && code <= 57) {
        return code;               /* '0' .. '9' */
    }
    if (code == 42) {
        return '*';
    }
    if (code == 35) {
        return '#';
    }
    return 0;
}

/*
 * Displayable.getKeyChar(): the character of the key that was pressed.
 *
 * The runtime had no getKeyChar() at all, so a title that asked for it - which
 * is what a Canvas that draws its own editor does - got a NoSuchMethodError on
 * the first key press and the input was lost.
 */
NJFN(d_getKeyChar)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_DISPLAYABLE, NJ_F_D_KEYCHAR, D_INT);
    return NJ_OK;
}

static int nj_midp_key_char_inner(nj_vm *vm, int key, int down, nj_u4 ch);
static int nj_midp_pointer_inner(nj_vm *vm, int x, int y, int kind);

int nj_midp_key_char(nj_vm *vm, int key, int down, nj_u4 ch)
{
    int r;

    if (vm) {
        vm->in_callback++;
    }
    r = nj_midp_key_char_inner(vm, key, down, ch);
    if (vm) {
        vm->in_callback--;
    }
    return r;
}

int nj_midp_pointer(nj_vm *vm, int x, int y, int kind)
{
    int r;

    if (vm) {
        vm->in_callback++;
        /* The single-pointer entry points (tests, desktop mouse) feed the
         * Nokia listener as finger 0 so a touchscreen title still sees them. */
        nj_nokia_mpt_pointer(vm, 0, x, y, kind);
    }
    r = nj_midp_pointer_inner(vm, x, y, kind);
    if (vm) {
        vm->in_callback--;
    }
    return r;
}

/*
 * Multi-touch entry point.
 *
 * Every finger updates the Nokia MultipointTouch listener, because that API
 * reports the whole hand.  The Canvas pointer callbacks stay single-pointer:
 * the first finger down owns them, extra fingers neither press nor drag them,
 * and the owner is released only when that finger lifts.  That matches what a
 * handset with the Nokia API did (its touch UI drove the listener and the
 * Canvas callbacks were not called for every finger).
 */
int nj_midp_pointer_multi(nj_vm *vm, int id, int x, int y, int kind)
{
    nj_ref d;
    int owner;
    int cx = x, cy = y;
    int primary;
    int r;

    if (!vm) {
        return 0;
    }
    owner = (int)vm->ptr_owner_plus1 - 1;
    d = nj_midp_current(vm);
    if (!d) {
        return 0;
    }
    if (isa(vm, d, NJ_C_CANVAS)) {
        int cw = fget(vm, d, NJ_C_CANVAS, F_C_WIDTH, D_INT);
        int ch = fget(vm, d, NJ_C_CANVAS, F_C_HEIGHT, D_INT);
        nj_surface *s = nj_midp_screen(vm);

        if (s && cw > 0 && ch > 0 && (cw != s->width || ch != s->height)) {
            cx = x * cw / s->width;
            cy = y * ch / s->height;
        }
    }
    if (id >= 0) {
        nj_nokia_mpt_pointer(vm, id, cx, cy, kind);
    }
    if (kind == NJ_POINTER_DOWN) {
        if (owner < 0) {
            owner = id;
        }
        primary = (owner == id);
    } else {
        /*
         * A move/lift without a recorded down still belongs to the single
         * pointer: desktop mouse ports and the scripted fixtures send bare
         * drags, and before multi-touch every pointer event reached the
         * Canvas.  Only a second finger (an id that never owned the canvas)
         * is filtered out.
         */
        if (owner < 0) {
            owner = id;
        }
        primary = (owner == id);
    }
    if (primary && id >= 0 && id < 255) {
        vm->ptr_owner_plus1 = (nj_u1)(owner + 1);
    }
    if (!primary) {
        return 1;   /* the listener consumed it; Canvas was not the owner */
    }
    vm->in_callback++;
    r = nj_midp_pointer_inner(vm, x, y, kind);
    vm->in_callback--;
    if (kind == NJ_POINTER_UP && owner == id) {
        vm->ptr_owner_plus1 = 0;
    }
    return r;
}

int nj_midp_key(nj_vm *vm, int key, int down)
{
    return nj_midp_key_char(vm, key, down, 0u);
}

static int nj_midp_key_char_inner(nj_vm *vm, int key, int down, nj_u4 ch)
{
    nj_ref d;
    int code;
    int consumed = 0;
    nj_value a[1];

    if (!vm) {
        return 0;
    }
    d = nj_midp_current(vm);
    if (!d) {
        return 0;
    }
    code = nj_key_to_midp(key);
    if (code == 0 && key != 0) {
        /* Not a key we know: pass the raw value on so a Canvas can still see
         * it through getKeyCode()/getGameAction(). */
        code = (key > 0 && key < 0x10000) ? key : 0;
    }
    if (code == 0 && ch != 0u && ch < 0x10000u) {
        /* A typed character with no key of its own: the character IS the code.
         * A Canvas that draws its own editor expects to see the key it
         * pressed, and there is no keypad key for a letter. */
        code = (int)ch;
    }
    if (down) {
        /* Remember the character for getKeyChar().  The port's character wins:
         * it is what the user actually typed. */
        fput(vm, d, NJ_C_DISPLAYABLE, NJ_F_D_KEYCHAR, D_INT,
             ch != 0u ? (int)ch : midp_key_char(code));
    }

    if (isa(vm, d, NJ_C_CANVAS)) {
        int suppressed = isa(vm, d, NJ_C_GAMECANVAS) &&
                         fget(vm, d, NJ_C_GAMECANVAS, F_GC_SUPPRESS, D_BOOL);
        canvas_keys_update(vm, d, code, down);

        /*
         * A soft key belongs to the COMMANDS when the Canvas has any.  The
         * check is on key-down only: a soft key that fired on release as well
         * would run the command twice for one press.
         */
        if (down && (key == NJ_KEY_SOFT_LEFT || key == NJ_KEY_SOFT_RIGHT)
            && cmd_count(vm, d) > 0) {
            (void)canvas_visible(vm, d);
            if (canvas_command_activate(vm, d, key)) {
                return 1;
            }
        }

        if (code != 0) {
            /* Commands and built-in widgets use the logical keys above. Only
             * the Java Canvas receives handset-specific raw soft-key codes. */
            if (vm->motorola_softkeys && key == NJ_KEY_SOFT_LEFT) {
                code = -21;
            } else if (vm->motorola_softkeys && key == NJ_KEY_SOFT_RIGHT) {
                code = -22;
            }
            a[0].i = code;
            if (!suppressed) {
                (void)canvas_visible(vm, d);
                (void)canvas_call(vm, d, down ? "keyPressed" : "keyReleased", 1,
                                  a);
            }
            consumed = 1;
        }
        /*
         * An exception raised by keyPressed()/keyReleased() - including the
         * AbstractMethodError for an unimplemented hook - is left pending so
         * the caller sees it.
         */
        if (vm->exception) {
            return consumed;
        }
    }
    if (!consumed) {
        /*
         * A built-in screen owns the keyboard entirely: a MIDlet never sees a
         * key while a Form/List/TextBox/Alert is showing, so the event counts
         * as consumed whether or not it moved the selection.  Returning 0 here
         * would invite the runner to act on a key the application is using as
         * a menu.
         */
        (void)displayable_key(vm, d, code, down);
        consumed = 1;
    }
    if (vm->exception) {
        return consumed;
    }
    /* A self-flushing GameCanvas publishes after its input-driven rendering
     * is complete. Do not turn input delivery into an implicit buffer copy;
     * a repaint explicitly queued by the callback remains pending. */
    if (consumed && !((vm->app_painted & 2u) && isa(vm, d, NJ_C_GAMECANVAS))) {
        nj_midp_repaint(vm);
    }
    return consumed;
}

int nj_midp_key_repeat(nj_vm *vm, int key)
{
    nj_ref d;
    if (!vm || !(d = nj_midp_current(vm))) {
        return 0;
    }
    /* Keep host repeat for List/Form navigation, but honor Canvas's advertised
     * hasRepeatEvents() == false without changing its held/latch state. */
    if (isa(vm, d, NJ_C_CANVAS)) {
        return 1;
    }
    /*
     * A focused CustomItem sees keyRepeated for the same keys that get
     * keyPressed; UP/DOWN keep repeating the Form's navigation instead.
     */
    {
        int code = nj_key_to_midp(key);
        if (code != 0 && !ui_is_up(code) && !ui_is_down(code) &&
            code != NJ_MIDP_KEY_SOFT1 && code != NJ_MIDP_KEY_SOFT2 &&
            isa(vm, d, NJ_C_FORM) &&
            form_customitem_key(vm, d, "keyRepeated", code)) {
            return 1;
        }
    }
    return nj_midp_key(vm, key, 1);
}

static int nj_midp_pointer_inner(nj_vm *vm, int x, int y, int kind)
{
    nj_ref d;
    int cx = x, cy = y;
    nj_value a[2];

    if (!vm) {
        return 0;
    }
    d = nj_midp_current(vm);
    if (!d) {
        return 0;
    }
    if (isa(vm, d, NJ_C_CANVAS)) {
        int cw = fget(vm, d, NJ_C_CANVAS, F_C_WIDTH, D_INT);
        int ch = fget(vm, d, NJ_C_CANVAS, F_C_HEIGHT, D_INT);
        nj_surface *s = nj_midp_screen(vm);
        const char *method;

        if (s && cw > 0 && ch > 0 && (cw != s->width || ch != s->height)) {
            cx = x * cw / s->width;
            cy = y * ch / s->height;
        }
        /*
         * A move is NOT a press.
         *
         * This used to be `down ? "pointerPressed" : "pointerReleased"`, and
         * NJ_EV_POINTER_MOVE arrives as 2 - truthy - so every drag reported
         * another press: a MIDlet following a finger got a stream of
         * pointerPressed() at the new coordinates and never one
         * pointerDragged(), while F_C_PRESSED was rewritten and the key state
         * was disturbed on every move.  pointerDragged is in the Canvas
         * contract and was simply unreachable.
         */
        if (kind == NJ_POINTER_MOVE) {
            method = "pointerDragged";
        } else {
            method = (kind == NJ_POINTER_DOWN) ? "pointerPressed" : "pointerReleased";
            canvas_keys_update(vm, d, 0, (kind == NJ_POINTER_DOWN));
        }
        a[0].i = cx;
        a[1].i = cy;
        if (!canvas_visible(vm, d)) {
            nj_clear_exception(vm);
            return 1;
        }
        /* Multi-touch titles drive their own UI from the Nokia listener;
         * that feed happens in nj_midp_pointer_multi()/nj_midp_pointer(), one
         * event per finger, before this single-pointer dispatch. */
        (void)canvas_call(vm, d, method, 2, a);
        if (vm->exception) {
            return 1;   /* the MIDlet's exception is the caller's to handle */
        }
        /* The pressed flag means "a pointer is down", which a move does not
         * change: clearing it here would make a drag look like a release to
         * every Canvas that reads isPointerPressed(). */
        if (kind != NJ_POINTER_MOVE) {
            fput(vm, d, NJ_C_CANVAS, F_C_PRESSED, D_BOOL,
                 (kind == NJ_POINTER_DOWN) ? 1 : 0);
        }
        if (!((vm->app_painted & 2u) && isa(vm, d, NJ_C_GAMECANVAS)))
            nj_midp_repaint(vm);
        return 1;
    }
    /* Built-in editors must focus the row under the finger. Treating a tap
     * as FIRE on the old focus could submit a registration Form instead of
     * opening its TextField (and never selected its password field). Use the
     * renderer's measurements, including title/ticker and row gaps. */
    if (kind == NJ_POINTER_DOWN &&
        (isa(vm, d, NJ_C_FORM) || isa(vm, d, NJ_C_TEXTBOX))) {
        nj_surface *s = nj_midp_screen(vm);
        nj_gfx g;
        ui_frame uf;
        nj_ref it = NULL;
        if (!s || x < 0 || x >= s->width || y < 0 || y >= s->height) {
            return 0;
        }
        nj_midp_gfx_init(vm, &g, s);
        ui_setup(vm, &g, d, &uf);
        if (y >= uf.content_y && y < uf.content_y + uf.content_h) {
            if (isa(vm, d, NJ_C_TEXTBOX)) {
                it = d;
            } else {
                nj_ref items = rget(vm, d, NJ_C_FORM, "fmItems", D_ITEMARR);
                nj_s4 n = fget(vm, d, NJ_C_FORM, "fmCount", D_INT);
                nj_s4 i;
                (void)form_layout(vm, d, &uf, 1);
                nj_s8 row_y = (nj_s8)uf.content_y-uf.scroll;
                for (i = 0; items && i < n && (nj_u4)i < items->length; i++) {
                    int h;
                    it = nj_array_get_ref(items, (nj_u4)i);
                    h = form_line_height(vm, it, &uf);
                    if (y >= row_y && y < row_y + h - UI_ROW_GAP) {
                        fput(vm, d, NJ_C_FORM, "fmIndex", D_INT, i);
                        break;
                    }
                    row_y += h;
                    it = NULL;
                }
            }
            if (!it) { return 0; }
            if (isa(vm, it, NJ_C_TEXTFIELD) || isa(vm, it, NJ_C_TEXTBOX)) {
                nj_ref disp = nj_midp_display(vm);
                /* A new session also reopens an IME dismissed with Android
                 * Back, even when the same editor and text remain focused. */
                if (disp) { rput(vm, disp, NJ_C_DISPLAY, "dpImeFocus", D_ITEM, NULL); }
                nj_midp_text_input_sync(vm);
                nj_midp_repaint(vm);
                return 1;
            }
            nj_midp_text_input_sync(vm);
            (void)form_item_activate(vm, d);
            nj_midp_repaint(vm);
            return 1;
        }
        /* Title/ticker taps do not activate a Form command. */
        if (y < s->height - UI_BAR_H) { return 0; }
    }
    /* A drag on a menu is not an activation. */
    if (kind == NJ_POINTER_DOWN) {
        int consumed = screen_activate(vm, d);
        nj_midp_repaint(vm);
        return consumed;
    }
    return 0;
}

/* ================================================================== */
/* nj_midp_paint - one frame                                           */
/* ================================================================== */
static nj_status nj_midp_paint_body(nj_vm *vm);

/*
 * A paint is atomic, and it may block: a title that loads assets from paint()
 * sleeps between the reads.  While that sleep runs, vm_invoke()'s pump offers
 * a frame (nj_midp_frame() refuses it while vm->paint_active is set), and a
 * title whose paint state machine is advanced twice hangs itself - see the
 * comment at the field in nj_internal.h and
 * docs/notes/2026-10-27-street-fighter-loader-hang.md.
 *
 * The flag is saved and restored rather than cleared so a synchronous paint
 * requested from a UI callback (serviceRepaints) nests correctly.
 */
nj_status nj_midp_paint(nj_vm *vm)
{
    nj_status st;
    nj_u1 prev;
    nj_thread *prev_owner;

    if (!vm) {
        return NJ_ERR;
    }
    prev = vm->paint_active;
    prev_owner = vm->paint_owner;
    vm->paint_owner = vm->cur;
    vm->paint_active = 1u;
    st = nj_midp_paint_body(vm);
    vm->paint_active = prev;
    vm->paint_owner = prev_owner;
    if (st == NJ_OK && vm->fresh_paint &&
        vm->fresh_paint_ref == nj_midp_current(vm)) {
        /* An explicit paint of the newly current Displayable (a title's own
         * serviceRepaints() right after setCurrent, or a caller that paints
         * once for itself) satisfies the pending first-paint request. */
        vm->fresh_paint = 0u;
        vm->fresh_paint_ref = 0;
    }
    if (prev == 0u) {
        /* A serviceRepaints() caller on another thread was waiting for this
         * paint; it may continue after the attempt - including a failed one,
         * or the waiter would park for ever (都市赛车6火线追击_2230 exhausted
         * the scheduler this way and showed a black screen). */
        nj_vm_paint_done(vm);
    }
    return st;
}

static nj_status nj_midp_paint_body(nj_vm *vm)
{
    if (!vm) {
        return NJ_ERR;
    }
    vm->paints++;
    /* Remember that this frame has been painted: the runner paints on top of
     * whatever the application did only when the application did not paint
     * itself (see the frame hook in nj_lib_midlet.c). */
    if (vm->in_paint) {
        vm->app_painted |= 1u;   /* serviceRepaints() asked for this one */
        vm->app_painted_frame = 1u;
    }
    vm->painted_in_frame = 1u;
    /* Consume this request before callbacks: repaint() from paint/showNotify
     * belongs to a later cycle and must survive this paint's return. */
    vm->repaint_pending = 0u;
    nj_ref d;
    nj_surface *scr;
    nj_ref buf = NULL;
    nj_surface buf_surf;
    int w, h;

    /* An Alert timeout that came due since the last frame is the frame-pump
     * equivalent of the reference timer thread waking up on the event
     * thread: dismiss before this frame paints, so the restored screen is
     * what the frame shows. */
    alert_frame_check(vm);
    scr = nj_midp_screen(vm);
    if (!scr) {
        return NJ_ERR;
    }
    d = nj_midp_current(vm);
    if (!d) {
        nj_surface_fill(scr, 0xFF000000u);
        nj_midp_hd_invalidate(vm, scr);
        return NJ_OK;
    }
    w = scr->width;
    h = scr->height;

    if (isa(vm, d, NJ_C_CANVAS) && !isa(vm, d, NJ_C_GAMECANVAS)) {
        nj_ref g;
        buf = canvas_ensure_buffer(vm, d, w, h);
        if (!buf) {
            nj_clear_exception(vm);
            return NJ_ERR;
        }
        /*
         * The application draws into its own buffer through a Graphics that
         * targets it; paint() is abstract on Canvas, so a subclass that does
         * not implement it gets AbstractMethodError rather than a silent blank
         * frame.
         */
        g = frame_graphics(vm, buf);
        if (!g) {
            return NJ_ERR;   /* names the class; not a silent blank frame */
        }
        {
            int why = 0;
            if (!canvas_call_paint_rooted(vm, d, g, &why)) {
                /*
                 * Leave a real exception pending if there is one: paint() is
                 * abstract on Canvas, so "method not implemented" is exactly
                 * what the caller must see.
                 *
                 * If there is NO exception, do not invent one.  The old code
                 * fabricated "AbstractMethodError: paint" here for any failure,
                 * including ones that have nothing to do with abstractness -
                 * which sent a whole debugging session after the wrong bug.
                 * Say what is actually known instead: the class and the
                 * nj_status the call returned (NJ_ERR_HALT, NJ_ERR_NOMEM, ...)
                 * are the two facts that discriminate the real causes.
                 *
                 * NJ_ERR_HALT (-3) is not a paint failure at all: it means the
                 * RUN is ending (the frame budget ran out while this paint was
                 * in flight, run_frame_hook returned stop and vm_invoke
                 * abandoned the call).  Fabricating a RuntimeException there
                 * made 火影忍者汉化版_10735 report "exception escaped into the
                 * frame loop" on a normal, successful run - a fault where none
                 * exists, at teardown, after the last frame.  Report it as the
                 * benign stop it is and leave no exception for the caller.
                 */
                if (why == NJ_ERR_HALT) {
                    if (vm->exception) {
                        nj_clear_exception(vm);
                    }
                    return NJ_OK;
                }
                if (!vm->exception) {
                    char mbuf[192];
                    nj_u4 n = 0u;
                    const char *q = "paint() on ";
                    const char *c = (d && d->cls) ? d->cls->name : "?";
                    const char *t = " failed without raising an exception (status ";
                    char num[16];
                    int ni = 0;
                    int v = why;
                    while (*q && n + 1u < sizeof(mbuf)) { mbuf[n++] = *q++; }
                    while (*c && n + 1u < sizeof(mbuf)) { mbuf[n++] = *c++; }
                    while (*t && n + 1u < sizeof(mbuf)) { mbuf[n++] = *t++; }
                    if (v < 0) {
                        if (n + 1u < sizeof(mbuf)) { mbuf[n++] = '-'; }
                        v = -v;
                    }
                    if (v == 0) {
                        num[ni++] = '0';
                    }
                    while (v > 0 && ni < (int)sizeof(num)) {
                        num[ni++] = (char)('0' + (v % 10));
                        v /= 10;
                    }
                    while (ni > 0 && n + 1u < sizeof(mbuf)) {
                        mbuf[n++] = num[--ni];
                    }
                    if (n + 2u < sizeof(mbuf)) { mbuf[n++] = ')'; }
                    mbuf[n] = '\0';
                    (void)nj_throw(vm, "java/lang/RuntimeException", mbuf);
                }
                return NJ_ERR;
            }
        }
        /*
         * Nokia CanvasItem overlays are composited onto the same backing
         * image after the canvas paint, so items draw on top of it.
         */
        nj_nokia_paint_canvas_items(vm, d, buf);
        /*
         * No blit here.  The buffer is mirrored onto the screen by
         * nj_midp_present() at the frame boundary, because a title may keep
         * drawing through the Graphics paint() was given after it returns.
         */
    } else if (isa(vm, d, NJ_C_GAMECANVAS)) {
        /*
         * The game package owns GameCanvas; this is only the fallback path for
         * a GameCanvas subclass that implements paint() too.
         */
        buf = canvas_ensure_buffer(vm, d, w, h);
        if (buf) {
            nj_ref g = frame_graphics(vm, buf);
            if (g) {
                (void)canvas_call_paint_rooted(vm, d, g, NULL);
                nj_clear_exception(vm);
                nj_nokia_paint_canvas_items(vm, d, buf);
            }
            if (nj_midp_surface(vm, buf, &buf_surf)) {
                nj_gfx blit;
                nj_image view;
                if (nj_midp_image_view(vm, buf, &view)) {
                    nj_midp_gfx_init(vm, &blit, scr);
                    nj_gfx_draw_image(&blit, &view, 0, 0, 0, 0, view.width,
                                      view.height);
                }
            }
        } else {
            nj_clear_exception(vm);
        }
    } else {
        /* An Image is a legitimate paint target for the built-in renderers. */
        buf = canvas_ensure_buffer(vm, d, w, h);
        if (!buf) {
            nj_clear_exception(vm);
            return NJ_ERR;
        }
        if (nj_midp_surface(vm, buf, &buf_surf)) {
            nj_gfx g;
            nj_image view;
            nj_midp_gfx_init(vm, &g, &buf_surf);
            displayable_render(vm, &g, d);
            /* A Screen has no buffer field of its own - canvas_ensure_buffer
             * returns a fresh image for it - so the screen must be updated
             * here, before the temporary is dropped. */
            if (nj_midp_image_view(vm, buf, &view)) {
                nj_gfx blit;
                nj_midp_gfx_init(vm, &blit, scr);
                nj_gfx_draw_image(&blit, &view, 0, 0, 0, 0, view.width,
                                  view.height);
            }
        }
    }
    return NJ_OK;
}

/* ================================================================== */
/* Display                                                             */
/* ================================================================== */
nj_ref nj_midp_display(nj_vm *vm)
{
    nj_ref d;

    if (!vm) {
        return NULL;
    }
    if (vm->display) {
        return vm->display;
    }
    d = nj_object_new(vm, NJ_C_DISPLAY);
    if (!d) {
        return NULL;   /* the pending exception names the class */
    }
    rput(vm, d, NJ_C_DISPLAY, F_DISP_CUR, D_DISPLAY, NULL);
    rput(vm, d, NJ_C_DISPLAY, F_DISP_ALERT, D_DISPLAY, NULL);
    rputs(vm, NJ_C_DISPLAY, "sDisplay", D_DISPLAYS, d);
    vm->display = d;
    return d;
}

nj_ref nj_midp_current(nj_vm *vm)
{
    nj_ref d;

    if (!vm) {
        return NULL;
    }
    if (vm->current_displayable) {
        return vm->current_displayable;
    }
    d = nj_midp_display(vm);
    if (!d) {
        return NULL;
    }
    return rget(vm, d, NJ_C_DISPLAY, F_DISP_CUR, D_DISPLAY);
}

/* Tell the outgoing Canvas it is no longer visible. */
static void displayable_hide(nj_vm *vm, nj_ref d)
{
    if (!d) {
        return;
    }
    if (isa(vm, d, NJ_C_CANVAS) &&
        fget(vm, d, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL)) {
        (void)canvas_call(vm, d, "hideNotify", 0, NULL);
        fput(vm, d, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL, 0);
        fput(vm, d, NJ_C_CANVAS, F_C_PRESSED, D_BOOL, 0);
        if (vm->exception) {
            nj_clear_exception(vm);
        }
    }
}

nj_status nj_midp_set_current(nj_vm *vm, nj_ref d)
{
    nj_ref disp;

    if (!vm) {
        return NJ_ERR;
    }
    disp = nj_midp_display(vm);
    if (!disp) {
        return NJ_ERR;
    }
    {
        nj_ref old = nj_midp_current(vm);
        if (old && old != d) {
            displayable_hide(vm, old);
        }
        if (old != d) {
            /* A new screen must not inherit the previous game's flush rate. */
            vm->app_painted = 0u;
            vm->app_paint_idle = 0u;
            vm->app_paint_period = 0u;
        }
    }
    rput(vm, disp, NJ_C_DISPLAY, F_DISP_CUR, D_DISPLAY, d);
    vm->current_displayable = d;
    vm->fresh_paint = 1u;
    vm->fresh_paint_ref = d;
    if (vm->port != NULL && vm->port->async_show) {
        /* Queue a handset-style show event.  d is rooted through
         * vm->current_displayable until delivery (or replacement). */
        vm->show_pending = 1u;
        vm->show_ref = d;
    }
    /*
     * Deliver the first sizeChanged() while the MIDlet thread that called
     * setCurrent() still owns the stack.  This is what a handset does: the
     * Canvas is already screen-sized when setCurrent() returns, and games such
     * as NeonRunner depend on that callback landing before their own game
     * thread starts running.  A title that throws here (some assume state that
     * only exists after startApp() returns) keeps the old lazy delivery: the
     * exception is dropped and canvas_visible() retries on the first paint.
     */
    if (isa(vm, d, NJ_C_CANVAS) &&
        !fget(vm, d, NJ_C_CANVAS, F_C_VISIBLE, D_BOOL) &&
        !canvas_deliver_size(vm, d)) {
        nj_clear_exception(vm);
    }
    /*
     * showNotify() is deliberately NOT delivered here.
     *
     * On a real device setCurrent() returns before the Displayable is shown:
     * showNotify() arrives later, on the event thread, and the first paint
     * follows it.  Delivering it synchronously made the Canvas "visible" the
     * instant setCurrent() returned, which changes what the MIDlet is allowed
     * to do next - Displayable.setFullScreenMode() must throw
     * IllegalStateException while the Displayable is visible, so
     *
     *     Display.getDisplay(this).setCurrent(canvas);
     *     canvas.setFullScreenMode(true);
     *
     * threw during construction for 开心农场.  That sequence is legal on the
     * phones these titles were written for, and there is no other way to ask
     * for full screen before the first frame.
     *
     * The paint path calls canvas_visible() before paint(), so showNotify()
     * still runs first - it just runs on the frame that shows the Canvas
     * rather than inside setCurrent().
     */
    nj_midp_repaint(vm);
    c_paint_now(vm);
    return NJ_OK;
}

NJFN(disp_getDisplay)
{
    nj_ref d = nj_midp_display(vm);
    if (!d) {
        return new_failed(vm);
    }
    ret->r = d;
    return NJ_OK;
}

NJFN(disp_setCurrent)
{
    nj_ref arg = NJ_ARG_REF(args, 0);

    /*
     * Display.setCurrent(Alert) remembers the current screen as the Alert's
     * next screen before showing it (Display.java calls setNextScreen()), so
     * the timeout/default command can return to it.  The two-argument form
     * below does the same explicitly.
     */
    if (arg && isa(vm, arg, NJ_C_ALERT)) {
        nj_ref disp = nj_midp_display(vm);
        nj_ref cur = nj_midp_current(vm);

        if (!disp) {
            return NJ_ERR;
        }
        if (cur && cur != arg) {
            rput(vm, disp, NJ_C_DISPLAY, F_DISP_ALERT, D_DISPLAY, cur);
        }
        alert_timer_consume_stale(vm, arg);
    }
    return nj_midp_set_current(vm, arg);
}

NJFN(disp_setCurrent_alert)
{
    nj_ref alert = NJ_ARG_REF(args, 0);
    nj_ref next = NJ_ARG_REF(args, 1);
    nj_ref disp = nj_midp_display(vm);

    if (!disp) {
        return NJ_ERR;
    }
    if (!alert) {
        return nj_throw(vm, "java/lang/NullPointerException", "alert is null");
    }
    if (!next) {
        return nj_throw(vm, "java/lang/NullPointerException",
                        "next displayable is null");
    }
    if (isa(vm, next, NJ_C_ALERT)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "next must not be an Alert");
    }
    rput(vm, disp, NJ_C_DISPLAY, F_DISP_ALERT, D_DISPLAY, next);
    alert_timer_consume_stale(vm, alert);
    return nj_midp_set_current(vm, alert);
}

/*
 * setCurrentItem(Item): the screen the item belongs to becomes current and the
 * built-in renderer focuses that row.  It is a hint, so an item that is not on
 * any screen is simply ignored.
 */
NJFN(disp_setCurrentItem)
{
    nj_ref item = NJ_ARG_REF(args, 0);
    nj_ref owner;

    if (!item) {
        return nj_throw(vm, "java/lang/NullPointerException", "item is null");
    }
    owner = rget(vm, item, NJ_C_ITEM, "itOwner", D_FORM);
    if (!owner) {
        owner = rget(vm, item, NJ_C_ITEM, "itOwner", NJ_C_DISPLAYABLE);
    }
    if (!owner) {
        return NJ_OK;
    }
    {
        nj_ref items = rget(vm, owner, NJ_C_FORM, "fmItems", D_ITEMARR);
        nj_s4 n = fget(vm, owner, NJ_C_FORM, "fmCount", D_INT);
        nj_s4 i;
        for (i = 0; i < n && items && (nj_u4)i < items->length; i++) {
            if (nj_array_get_ref(items, (nj_u4)i) == item) {
                fput(vm, owner, NJ_C_FORM, "fmIndex", D_INT, i);
                break;
            }
        }
    }
    return nj_midp_set_current(vm, owner);
}

NJFN(disp_getCurrent)
{
    ret->r = nj_midp_current(vm);
    return NJ_OK;
}

NJFN(disp_isColor)
{
    /*
     * Every pixel format this runtime supports is a colour format.  RGB565 has
     * 65536 of them; calling it "not colour" is exactly backwards, and it is
     * the kind of backwards that only shows up when a game gates on it:
     *
     *     if (!myDisplay.isColor() || myDisplay.numColors() < 256)
     *         throw new Exception("game requires full-color screen");
     *
     * which is how three of the corpus titles came to refuse to start on a
     * 16-bit display that is perfectly capable of running them.
     *
     * There is no monochrome format to test for.  If one is ever added, this is
     * where the test goes.
     */
    ret->i = 1;
    return NJ_OK;
}

NJFN(disp_numColors)
{
    ret->i = (vm->screen.format == NJ_PIXFMT_RGB565) ? 65536 : 16777216;
    return NJ_OK;
}

NJFN(disp_numAlphaLevels)
{
    ret->i = (vm->midp_flags & NJ_MIDP_SUPPORTS_ALPHA) ? 256 : 1;
    return NJ_OK;
}

NJFN(disp_flashBacklight)
{
    NJ_UNUSED(args);
    return NJ_OK;   /* no backlight on a desktop port */
}

NJFN(disp_vibrate)
{
    nj_s4 ms = NJ_ARG_INT(args, 0);
    if (ms < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative duration");
    }
    if (vm->port && vm->port->vibrate) {
        vm->port->vibrate(vm->port->ud, (int)ms);
    }
    return NJ_OK;
}

NJFN(disp_getBestImageWidth)
{
    nj_s4 lvl = NJ_ARG_INT(args, 0);
    nj_surface *s = nj_midp_screen(vm);
    ret->i = s ? s->width : (nj_s4)NJ_SCREEN_WIDTH;
    NJ_UNUSED(lvl);
    return NJ_OK;
}

NJFN(disp_getBestImageHeight)
{
    nj_s4 lvl = NJ_ARG_INT(args, 0);
    nj_surface *s = nj_midp_screen(vm);
    ret->i = s ? s->height : (nj_s4)NJ_SCREEN_HEIGHT;
    NJ_UNUSED(lvl);
    return NJ_OK;
}

/*
 * getColor(int colorSpecifier): the colour the device paints each of the six
 * documented screen parts with.  The palette below IS the one the runtime
 * paints with, so a game that themes itself from these values matches the
 * system screens instead of guessing.
 */
static const nj_u4 disp_palette[6] = {
    UI_BG,      /* COLOR_BACKGROUND             */
    UI_TEXT,    /* COLOR_FOREGROUND             */
    UI_SEL_BG,  /* COLOR_HIGHLIGHTED_BACKGROUND */
    UI_SEL_FG,  /* COLOR_HIGHLIGHTED_FOREGROUND */
    UI_BORDER,  /* COLOR_BORDER                 */
    UI_BORDER   /* COLOR_HIGHLIGHTED_BORDER     */
};

NJFN(disp_getColor)
{
    nj_s4 spec = NJ_ARG_INT(args, 0);

    if (spec < 0 || spec > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "invalid color specifier");
    }
    ret->i = (nj_s4)(disp_palette[spec] & 0x00FFFFFFu);   /* 0x00RRGGBB */
    return NJ_OK;
}

/* The boolean spelling of the same query, which some compile stubs declare:
 * "does the device support this colour".  Every specifier above is supported,
 * and an invalid one throws exactly as the int form does. */
NJFN(disp_getColor_bool)
{
    nj_s4 spec = NJ_ARG_INT(args, 0);

    if (spec < 0 || spec > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "invalid color specifier");
    }
    ret->i = 1;
    return NJ_OK;
}

/* getBorderStyle(boolean highlighted): this runtime draws a solid border in
 * both states (Graphics.SOLID is 0), so that is the honest answer. */
NJFN(disp_getBorderStyle)
{
    NJ_UNUSED(args);
    ret->i = 0;   /* Graphics.SOLID */
    return NJ_OK;
}

/* MIDP serializes these callbacks after the pending repaint cycle, including
 * its buffer switch. The frame pump captures a prefix before painting and
 * delivers it after present; painting itself is not the event queue driver. */
NJFN(disp_callSerially)
{
    nj_ref self = NJ_THIS(args);
    nj_ref r = NJ_ARG_REF(args, 0);
    nj_ref q;
    nj_u4 roots = vm->nroots;
    nj_status st;
    nj_value a[1];

    if (!r) {
        return nj_throw(vm, "java/lang/NullPointerException", "runnable is null");
    }
    q = rget(vm, self, NJ_C_DISPLAY, "dpQueue", D_VECTOR);
    if (!q) {
        q = nj_object_new(vm, "java/util/Vector");
        if (!q) {
            return nj_throw_oom(vm);
        }
        (void)nj_root(vm, q);
        if (vm->nroots != roots + 1u) {
            return nj_throw_oom(vm);
        }
        st = nj_call_special(vm, q, "java/util/Vector", "<init>", "()V",
                             NULL, NULL);
        if (st != NJ_OK) {
            vm->nroots = roots;
            return st;
        }
        rput(vm, self, NJ_C_DISPLAY, "dpQueue", D_VECTOR, q);
    }
    a[0].r = r;
    st = nj_call(vm, q, "java/util/Vector", "addElement",
                 "(Ljava/lang/Object;)V", a, NULL);
    vm->nroots = roots;
    return vm->exception ? NJ_ERR : st;
}

int nj_midp_serially_pending(nj_vm *vm)
{
    nj_ref q;
    nj_s4 count;
    if (!vm || vm->paint_active || vm->in_paint || vm->in_callback ||
        vm->exception || !vm->display) {
        return 0;
    }
    q = rget(vm, vm->display, NJ_C_DISPLAY, "dpQueue", D_VECTOR);
    if (!q) {
        return 0;
    }
    /* dpQueue is our private Vector, so querying its length needs no Java
     * callback, allocation or scheduler turn at the pre-paint boundary. */
    count = fget(vm, q, "java/util/Vector", "elementCount", D_INT);
    return count > 64 ? 64 : count > 0 ? (int)count : 0;
}

void nj_midp_dispatch_serially(nj_vm *vm, int pending)
{
    nj_ref q;
    nj_u4 roots;
    nj_u1 prev;
    nj_thread *prev_owner;
    int done;

    if (!vm || pending <= 0 || vm->paint_active || vm->in_paint ||
        vm->in_callback || vm->exception || !vm->display) {
        return;
    }
    q = rget(vm, vm->display, NJ_C_DISPLAY, "dpQueue", D_VECTOR);
    if (!q) {
        return;
    }
    roots = vm->nroots;
    (void)nj_root(vm, q);
    if (vm->nroots != roots + 1u) {
        return; /* Keep every queued entry for a later frame. */
    }
    prev = vm->paint_active;
    prev_owner = vm->paint_owner;
    vm->paint_owner = vm->cur;
    vm->paint_active = 1u;
    /* Nested frames may pump workers and present pixels, but must not deliver
     * another UI event while this callback is still executing. Only the prefix
     * captured BEFORE painting is eligible: paint/present/self re-queues wait
     * for the next cycle, even when this cycle had no paint at all. */
    for (done = 0; done < pending && done < 64; done++) {
        nj_ref r = nj_call_ref(vm, q, "java/util/Vector", "elementAt",
                              "(I)Ljava/lang/Object;",
                              &(nj_value){ .i = 0 });
        if (vm->exception || !r) {
            break;
        }
        (void)nj_root(vm, r);
        if (vm->nroots != roots + 2u) {
            break; /* Root before removal; a failed registration loses nothing. */
        }
        (void)nj_call(vm, q, "java/util/Vector", "removeElementAt", "(I)V",
                      &(nj_value){ .i = 0 }, NULL);
        if (!vm->exception) {
            (void)nj_call(vm, r, "java/lang/Runnable", "run", "()V", NULL, NULL);
        }
        vm->nroots = roots + 1u;
        if (vm->exception) {
            break;
        }
    }
    /* As before, an application callback failure ends this batch; the queued
     * remainder stays available on the next event-loop turn. */
    if (vm->exception) {
        nj_clear_exception(vm);
    }
    vm->paint_active = prev;
    vm->paint_owner = prev_owner;
    if (prev == 0u) {
        /* This dispatch is the only thing that held paint_active: any
         * serviceRepaints() caller parked on another thread may continue now.
         * Without this wake one such caller (都市赛车6火线追击_2230) waited for
         * ever and the scheduler declared a deadlock. */
        nj_vm_paint_done(vm);
    }
    vm->nroots = roots;
}

/* ================================================================== */
/* Item and the widgets                                                */
/* ================================================================== */

static void item_init_on(nj_vm *vm, nj_ref self)
{
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, NULL);
    fput(vm, self, NJ_C_ITEM, "itLayout", D_INT, 0);
    fput(vm, self, NJ_C_ITEM, "itPrefW", D_INT, -1);
    fput(vm, self, NJ_C_ITEM, "itPrefH", D_INT, -1);
    fput(vm, self, NJ_C_ITEM, "itCmdType", D_INT, -1);
    rput(vm, self, NJ_C_ITEM, "itDefaultCmd", D_CMD, NULL);
    rput(vm, self, NJ_C_ITEM, "itCmdListener", D_ICL, NULL);
    rput(vm, self, NJ_C_ITEM, "itOwner", NULL, NULL);
    rput(vm, self, NJ_C_ITEM, "itImage", D_IMAGE, NULL);
}

NJFN(item_init)
{
    item_init_on(vm, NJ_THIS(args));
    return NJ_OK;
}

NJFN(item_getLabel)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ITEM, "itLabel", D_STR);
    return NJ_OK;
}

NJFN(item_setLabel)
{
    rput(vm, NJ_THIS(args), NJ_C_ITEM, "itLabel", D_STR, NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(item_getLayout)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_ITEM, "itLayout", D_INT);
    return NJ_OK;
}

/* Item alignment occupies bits 0..1 and 4..5; MIDP 2.0 directives occupy
 * bits 8..14. In particular CENTER | NEWLINE_AFTER is the legal 0x203
 * used by JBenchmark 2's ChoiceGroup, ImageItem and Gauge. */
static int item_layout_valid(nj_s4 layout)
{
    return (layout & ~(nj_s4)0x7F33) == 0;
}

NJFN(item_setLayout)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 l = NJ_ARG_INT(args, 0);

    if (!item_layout_valid(l)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown layout directives");
    }
    fput(vm, self, NJ_C_ITEM, "itLayout", D_INT, l);
    if (l != -1) {
        fput(vm, self, NJ_C_ITEM, "itPrefW", D_INT, -1);
        fput(vm, self, NJ_C_ITEM, "itPrefH", D_INT, -1);
    }
    return NJ_OK;
}

NJFN(item_addCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);
    nj_s4 t;

    if (!c) {
        return nj_throw(vm, "java/lang/NullPointerException", "command is null");
    }
    t = fget(vm, c, NJ_C_COMMAND, "cmdType", D_INT);
    /* MIDP recommends ITEM commands, but permits other command types. */
    fput(vm, self, NJ_C_ITEM, "itCmdType", D_INT, t);
    return NJ_OK;
}

NJFN(item_removeCommand)
{
    NJ_UNUSED(args);
    return NJ_OK;
}

NJFN(item_setItemCommandListener)
{
    rput(vm, NJ_THIS(args), NJ_C_ITEM, "itCmdListener", D_ICL,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(item_getItemCommandListener)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ITEM, "itCmdListener", D_ICL);
    return NJ_OK;
}

NJFN(item_setDefaultCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);

    rput(vm, self, NJ_C_ITEM, "itDefaultCmd", D_CMD, c);
    return NJ_OK;
}

NJFN(item_getDefaultCommand)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ITEM, "itDefaultCmd", D_CMD);
    return NJ_OK;
}

NJFN(item_setPreferredSize)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = NJ_ARG_INT(args, 0);
    nj_s4 h = NJ_ARG_INT(args, 1);

    if (w < -1 || h < -1) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "preferred size must be -1 or positive");
    }
    fput(vm, self, NJ_C_ITEM, "itPrefW", D_INT, w);
    fput(vm, self, NJ_C_ITEM, "itPrefH", D_INT, h);
    return NJ_OK;
}

NJFN(item_getMinimumWidth)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = fget(vm, self, NJ_C_ITEM, "itPrefW", D_INT);
    ret->i = (w < 0) ? 0 : w;
    return NJ_OK;
}

NJFN(item_getMinimumHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 h = fget(vm, self, NJ_C_ITEM, "itPrefH", D_INT);
    ret->i = (h < 0) ? 0 : h;
    return NJ_OK;
}

NJFN(item_getPreferredWidth)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = fget(vm, self, NJ_C_ITEM, "itPrefW", D_INT);
    if (w < 0) {
        w = 0;
    }
    if (w == 0) {
        w = 64;   /* the native UI's natural width for an unsized Item */
    }
    ret->i = w;
    return NJ_OK;
}

NJFN(item_getPreferredHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 h = fget(vm, self, NJ_C_ITEM, "itPrefH", D_INT);
    if (h < 0) {
        h = UI_ITEM_H;
    }
    ret->i = h;
    return NJ_OK;
}

NJFN(item_notifyStateChanged)
{
    item_state_changed(vm, NJ_THIS(args));
    return NJ_OK;
}

/* The default Item renderer asks the item for its text and height. */
NJFN(item_njText)
{
    ret->r = NULL;
    return NJ_OK;
}

NJFN(item_njHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = NJ_ARG_INT(args, 0);
    nj_s4 h = fget(vm, self, NJ_C_ITEM, "itPrefH", D_INT);
    NJ_UNUSED(w);
    ret->i = (h > 0) ? h : UI_ITEM_H;
    return NJ_OK;
}

NJFN(item_njSelected)
{
    NJ_UNUSED(args);
    ret->r = NULL;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* CustomItem                                                          */
/* ------------------------------------------------------------------ */
/*
 * A CustomItem is an Item the game paints itself.  The C renderer cannot call
 * an abstract paint() through njDraw without a Graphics, and the Form path
 * does not expose its buffer to the item code, so each CustomItem owns a
 * private offscreen Image of its content rectangle.  paint() gets a Graphics
 * over that Image, in content coordinates, with a clip of exactly the content
 * rectangle; the result is blitted into the Form at the item's position.  One
 * Image and one Graphics live on the item, not one per frame.
 *
 * Everything the game can override is a normal virtual method: item_draw()
 * reaches customitem_render(), which calls getPrefContentWidth/Height and
 * paint() through nj_call(), so a Java subclass's overrides run.  The natives
 * below are only the MIDP default implementations.
 */
#define CI_MAX_W 1024
#define CI_MAX_H 2048

/* Query the content size and tell the item once when it changes. */
static void customitem_measure(nj_vm *vm, nj_ref self, int avail,
                               int *cw, int *ch)
{
    nj_value a[2];
    nj_s4 w, h, oldw, oldh;

    /*
     * MIDP gives the two calls different hints: getPrefContentHeight(width)
     * sees the available width, and getPrefContentWidth(height) sees the
     * height that was just chosen.
     */
    a[0].i = avail;
    h = nj_call_int(vm, self, NJ_C_CUSTOMITEM, "getPrefContentHeight", "(I)I",
                    a);
    if (vm->exception) {
        /* A broken sizing override must not leave the whole Form unpainted;
         * item_measure() takes the same view of njHeight(). */
        nj_clear_exception(vm);
        h = 0;
    }
    a[0].i = h;
    w = nj_call_int(vm, self, NJ_C_CUSTOMITEM, "getPrefContentWidth", "(I)I",
                    a);
    if (vm->exception) {
        nj_clear_exception(vm);
        w = 0;
    }
    if (w < 0) {
        w = 0;
    }
    if (h < 0) {
        h = 0;
    }
    if (avail > 0 && w > avail) {
        w = avail;
    }
    if (w > CI_MAX_W) {
        w = CI_MAX_W;
    }
    if (h > CI_MAX_H) {
        h = CI_MAX_H;
    }
    oldw = fget(vm, self, NJ_C_CUSTOMITEM, "ciContentW", D_INT);
    oldh = fget(vm, self, NJ_C_CUSTOMITEM, "ciContentH", D_INT);
    if (w != oldw || h != oldh) {
        fput(vm, self, NJ_C_CUSTOMITEM, "ciContentW", D_INT, w);
        fput(vm, self, NJ_C_CUSTOMITEM, "ciContentH", D_INT, h);
        a[0].i = w;
        a[1].i = h;
        (void)nj_call(vm, self, NJ_C_CUSTOMITEM, "sizeChanged", "(II)V", a,
                      NULL);
    }
    *cw = (int)w;
    *ch = (int)h;
}

/*
 * Make the offscreen Image and its Graphics match cw x ch and put the
 * Graphics back to the state a fresh one has: identity translate, the whole
 * Image as clip, black opaque ink.  The clip is the item rectangle by
 * construction, and because the Graphics is private to this item there is no
 * outer clip to save or restore.
 */
static nj_ref customitem_prepare(nj_vm *vm, nj_ref self, int cw, int ch)
{
    nj_ref img;
    nj_ref gfx;
    int iw = 0, ih = 0;

    if (cw <= 0 || ch <= 0) {
        return NULL;
    }
    img = rget(vm, self, NJ_C_CUSTOMITEM, "ciImage", D_IMAGE);
    if (img) {
        (void)img_dims(vm, img, &iw, &ih);
    }
    if (!img || iw != cw || ih != ch) {
        img = nj_midp_image_new(vm, cw, ch, 1);
        if (!img) {
            return NULL;
        }
        rput(vm, self, NJ_C_CUSTOMITEM, "ciImage", D_IMAGE, img);
        gfx = NULL;
    } else {
        gfx = rget(vm, self, NJ_C_CUSTOMITEM, "ciGraphics", D_GFX);
    }
    if (!gfx) {
        gfx = gfx_new(vm, img);
        if (!gfx) {
            return NULL;
        }
        rput(vm, self, NJ_C_CUSTOMITEM, "ciGraphics", D_GFX, gfx);
    } else if (gfx_reset(vm, gfx, img) != NJ_OK) {
        return NULL;
    }
    /* gfx_new() can collect: re-read the Image from the (rooted) item. */
    return rget(vm, self, NJ_C_CUSTOMITEM, "ciImage", D_IMAGE);
}

/*
 * Paint one CustomItem into the Form.  The label follows Item's convention
 * (small type above the content); the content height comes from njHeight(),
 * which is why form_line_height() and this renderer agree.
 */
static int customitem_render(nj_vm *vm, nj_gfx *g, nj_ref item,
                             const ui_frame *uf, int x, int y, int w,
                             int selected)
{
    nj_ref label = rget(vm, item, NJ_C_ITEM, "itLabel", D_STR);
    nj_ref img;
    nj_ref gfx;
    nj_image view;
    nj_value a[5];
    int cw = 0, ch = 0, labelh = 0, h;

    customitem_measure(vm, item, w, &cw, &ch);
    if (label && nj_string_len(label) > 0u) {
        nj_gfx_set_color(g, selected ? UI_SEL_FG : UI_DIM);
        labelh = ui_text(vm, g, uf->small, label, x, y, w);
        if (labelh < uf->small_h) labelh = uf->small_h;
    }
    img = customitem_prepare(vm, item, cw, ch);
    gfx = rget(vm, item, NJ_C_CUSTOMITEM, "ciGraphics", D_GFX);
    if (img && gfx && !vm->exception) {
        a[0].r = gfx;
        a[1].i = x;
        a[2].i = y + labelh;
        a[3].i = w;
        a[4].i = selected ? 1 : 0;
        (void)nj_call(vm, item, NJ_C_CUSTOMITEM, "njDraw",
                      "(L" NJ_C_GRAPHICS ";IIIZ)I", a, NULL);
        if (!vm->exception && nj_midp_image_view(vm, img, &view)) {
            nj_gfx_draw_image(g, &view, x, y + labelh, 0, 0, view.width,
                              view.height);
        }
    }
    h = labelh + ch;
    return (h > 0) ? h : UI_ITEM_H;
}

/* CustomItem(String label) */
NJFN(ci_init)
{
    nj_ref self = NJ_THIS(args);

    item_init_on(vm, self);
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, NJ_ARG_REF(args, 0));
    fput(vm, self, NJ_C_CUSTOMITEM, "ciPrefW", D_INT, -1);
    fput(vm, self, NJ_C_CUSTOMITEM, "ciPrefH", D_INT, -1);
    fput(vm, self, NJ_C_CUSTOMITEM, "ciContentW", D_INT, -1);
    fput(vm, self, NJ_C_CUSTOMITEM, "ciContentH", D_INT, -1);
    fput(vm, self, NJ_C_CUSTOMITEM, "ciMods", D_INT, -1);
    rput(vm, self, NJ_C_CUSTOMITEM, "ciImage", D_IMAGE, NULL);
    rput(vm, self, NJ_C_CUSTOMITEM, "ciGraphics", D_GFX, NULL);
    return NJ_OK;
}

/* The default paint() does nothing; a Java subclass overrides it. */
NJFN(ci_paint)
{
    NJ_UNUSED(args);
    return NJ_OK;
}

/* setPreferredSize(int w, int h): -1 means "no preference". */
NJFN(ci_setPreferredSize)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = NJ_ARG_INT(args, 0);
    nj_s4 h = NJ_ARG_INT(args, 1);

    if (w < -1 || h < -1) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "preferred size must be -1 or positive");
    }
    fput(vm, self, NJ_C_CUSTOMITEM, "ciPrefW", D_INT, w);
    fput(vm, self, NJ_C_CUSTOMITEM, "ciPrefH", D_INT, h);
    return NJ_OK;
}

/*
 * MIDP's defaults: the preferred size is the minimum size unless
 * setPreferredSize() supplied one.  getMinContentWidth/Height answer 0, which
 * is the smallest legal content rectangle.
 */
NJFN(ci_getPrefContentWidth)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = fget(vm, self, NJ_C_CUSTOMITEM, "ciPrefW", D_INT);

    if (w < 0) {
        w = nj_call_int(vm, self, NJ_C_CUSTOMITEM, "getMinContentWidth", "()I",
                        NULL);
    }
    ret->i = (w > 0) ? w : 0;
    return NJ_OK;
}

NJFN(ci_getPrefContentHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 h = fget(vm, self, NJ_C_CUSTOMITEM, "ciPrefH", D_INT);

    if (h < 0) {
        h = nj_call_int(vm, self, NJ_C_CUSTOMITEM, "getMinContentHeight", "()I",
                        NULL);
    }
    ret->i = (h > 0) ? h : 0;
    return NJ_OK;
}

NJFN(ci_getMinContentWidth)
{
    NJ_UNUSED(args);
    ret->i = 0;
    return NJ_OK;
}

NJFN(ci_getMinContentHeight)
{
    NJ_UNUSED(args);
    ret->i = 0;
    return NJ_OK;
}

NJFN(ci_getContentWidth)
{
    nj_s4 w = fget(vm, NJ_THIS(args), NJ_C_CUSTOMITEM, "ciContentW", D_INT);
    ret->i = (w > 0) ? w : 0;
    return NJ_OK;
}

NJFN(ci_getContentHeight)
{
    nj_s4 h = fget(vm, NJ_THIS(args), NJ_C_CUSTOMITEM, "ciContentH", D_INT);
    ret->i = (h > 0) ? h : 0;
    return NJ_OK;
}

/* The default notification is empty; the size is already recorded. */
NJFN(ci_sizeChanged)
{
    NJ_UNUSED(args);
    return NJ_OK;
}

NJFN(ci_repaint)
{
    nj_midp_repaint(vm);
    c_paint_now(vm);
    return NJ_OK;
}

/* CustomItem.invalidate(): mark the item dirty and let the next Form paint
 * pick the change up.  repaint() draws immediately; invalidate() must not. */
NJFN(ci_invalidate)
{
    nj_midp_repaint(vm);
    return NJ_OK;
}

/*
 * The modes the Form dispatcher actually delivers to a focused CustomItem:
 * key press, release and repeat.  Pointer events go to a Canvas only, and
 * traversal is not implemented, so neither is advertised.
 */
#define CI_MODES (4 | 8 | 16)   /* KEY_PRESS | KEY_RELEASE | KEY_REPEAT */

NJFN(ci_getInteractionModes)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 m = fget(vm, self, NJ_C_CUSTOMITEM, "ciMods", D_INT);

    if (m < 0) {
        m = CI_MODES;
        fput(vm, self, NJ_C_CUSTOMITEM, "ciMods", D_INT, m);
    }
    ret->i = m;
    return NJ_OK;
}

NJFN(ci_traverse)
{
    NJ_UNUSED(args);
    ret->i = 0;   /* boolean false: this runtime does not traverse items */
    return NJ_OK;
}

/* The same keycode -> game-action table Canvas uses. */
NJFN(ci_getGameAction)
{
    nj_s4 code = NJ_ARG_INT(args, 0);
    ret->i = midp_game_action(code);
    return NJ_OK;
}

NJFN(ci_traverseOut)
{
    NJ_UNUSED(args);
    return NJ_OK;
}

NJFN(ci_isFocusable)
{
    NJ_UNUSED(args);
    ret->i = 1;
    return NJ_OK;
}

#define CI_KEY_STUB(fn)           \
    NJFN(fn)                      \
    {                             \
        NJ_UNUSED(args);          \
        return NJ_OK;             \
    }

CI_KEY_STUB(ci_keyPressed)
CI_KEY_STUB(ci_keyReleased)
CI_KEY_STUB(ci_keyRepeated)
CI_KEY_STUB(ci_pointerPressed)
CI_KEY_STUB(ci_pointerReleased)
CI_KEY_STUB(ci_pointerDragged)

#undef CI_KEY_STUB

NJFN(ci_njText)
{
    ret->r = NULL;
    return NJ_OK;
}

NJFN(ci_njHeight)
{
    int cw = 0, ch = 0;

    customitem_measure(vm, NJ_THIS(args), NJ_ARG_INT(args, 0), &cw, &ch);
    ret->i = ch;
    return NJ_OK;
}

/*
 * Called by customitem_render() with the item's private Graphics.  paint()
 * runs in content coordinates; the caller blits the result into the Form.
 */
NJFN(ci_njDraw)
{
    nj_ref self = NJ_THIS(args);
    nj_ref gfx = NJ_ARG_REF(args, 0);
    nj_value a[3];
    nj_gfx g;
    nj_surface sc;
    nj_s4 cw = fget(vm, self, NJ_C_CUSTOMITEM, "ciContentW", D_INT);
    nj_s4 ch = fget(vm, self, NJ_C_CUSTOMITEM, "ciContentH", D_INT);

    if (!gfx || cw <= 0 || ch <= 0) {
        ret->i = (ch > 0) ? ch : 0;
        return NJ_OK;
    }
    /*
     * The Graphics belongs to this item alone, so the item rectangle is the
     * only clip there is to install and there is no outer clip to restore.
     * paint() sees content coordinates starting at (0, 0).
     */
    if (gfx_load(vm, gfx, &g, &sc)) {
        nj_gfx_set_clip(&g, 0, 0, (int)cw, (int)ch);
        gfx_store(vm, gfx, &g);
    }
    a[0].r = gfx;
    a[1].i = cw;
    a[2].i = ch;
    (void)nj_call(vm, self, NJ_C_CUSTOMITEM, "paint",
                  "(L" NJ_C_GRAPHICS ";II)V", a, NULL);
    ret->i = ch;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* StringItem / Spacer                                                 */
/* ------------------------------------------------------------------ */
/* PLAIN / HYPERLINK / BUTTON, mirroring StringItem's appearance modes. */
static const char *string_item_appearance(nj_s4 mode)
{
    switch ((int)mode) {
    case 1: return "> ";
    case 2: return "[ ";
    default: return "";
    }
}

/* StringItem(String label, String text[, int appearanceMode]) */
static nj_status si_init_common(nj_vm *vm, nj_ref self, nj_value *args,
                                nj_s4 mode)
{
    item_init_on(vm, self);
    if (mode < 0 || mode > 2) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown appearance mode");
    }
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, NJ_ARG_REF(args, 0));
    rput(vm, self, NJ_C_STRINGITEM, "siText", D_STR, NJ_ARG_REF(args, 1));
    fput(vm, self, NJ_C_STRINGITEM, "siMode", D_INT, mode);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(si_init)
{
    return si_init_common(vm, NJ_THIS(args), args, 0);
}

NJFN(si_init_mode)
{
    return si_init_common(vm, NJ_THIS(args), args, NJ_ARG_INT(args, 2));
}

NJFN(si_getFont)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_STRINGITEM, "siFont", D_FONT);
    return NJ_OK;
}

NJFN(si_setFont)
{
    nj_ref self = NJ_THIS(args);
    nj_ref f = NJ_ARG_REF(args, 0);
    if (!f) {
        return nj_throw(vm, "java/lang/NullPointerException", "font is null");
    }
    rput(vm, self, NJ_C_STRINGITEM, "siFont", D_FONT, f);
    return NJ_OK;
}

NJFN(si_getText)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_STRINGITEM, "siText", D_STR);
    return NJ_OK;
}

NJFN(si_setText)
{
    rput(vm, NJ_THIS(args), NJ_C_STRINGITEM, "siText", D_STR,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(si_getAppearanceMode)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_STRINGITEM, "siMode", D_INT);
    return NJ_OK;
}

NJFN(si_addCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);

    if (!c) {
        return nj_throw(vm, "java/lang/NullPointerException", "command is null");
    }
    rput(vm, self, NJ_C_STRINGITEM, "siCmd", D_CMD, c);
    return NJ_OK;
}

NJFN(si_removeCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);
    if (c && c == rget(vm, self, NJ_C_STRINGITEM, "siCmd", D_CMD)) {
        rput(vm, self, NJ_C_STRINGITEM, "siCmd", D_CMD, NULL);
    }
    return NJ_OK;
}

NJFN(si_setItemCommandListener)
{
    /* The dispatcher (item_command_dispatch) reads Item's itCmdListener for
     * every Item, StringItem included.  Writing a StringItem-only copy here
     * meant a listener set on a StringItem was never called. */
    rput(vm, NJ_THIS(args), NJ_C_ITEM, "itCmdListener", D_ICL,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(si_njText)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = rget(vm, self, NJ_C_STRINGITEM, "siText", D_STR);
    nj_ref cmd = rget(vm, self, NJ_C_STRINGITEM, "siCmd", D_CMD);
    nj_s4 mode = fget(vm, self, NJ_C_STRINGITEM, "siMode", D_INT);
    const char *prefix = string_item_appearance(mode);

    if (cmd && mode != 0) {
        nj_ref label = rget(vm, cmd, NJ_C_COMMAND, "cmdLabel", D_STR);
        nj_ref out;
        nj_u2 buf[128];
        int n = 0;
        const char *p = prefix;
        while (*p && n < 120) { buf[n++] = (nj_u2)(nj_u1)*p++; }
        if (s) {
            int i;
            nj_u4 sn = nj_string_len(s);
            for (i = 0; (nj_u4)i < sn && n < 120; i++) {
                buf[n++] = nj_string_chars(s)[i];
            }
        }
        if (label) {
            int i;
            nj_u4 ln = nj_string_len(label);
            buf[n++] = ' ';
            for (i = 0; (nj_u4)i < ln && n < 126; i++) {
                buf[n++] = nj_string_chars(label)[i];
            }
        }
        out = nj_new_string_utf16(vm, buf, n);
        if (!out) {
            return NJ_ERR;
        }
        ret->r = out;
        return NJ_OK;
    }
    ret->r = s;
    return NJ_OK;
}

NJFN(si_njHeight)
{
    const nj_font *f = nj_midp_font_for(vm, NULL);
    NJ_UNUSED(args);
    ret->i = (f ? f->height : 11) + 2;
    return NJ_OK;
}

NJFN(spacer_init)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 minw = NJ_ARG_INT(args, 0);
    nj_s4 minh = NJ_ARG_INT(args, 1);

    (void)item_init(vm, th, args, ret);
    if (minw < 0 || minh < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative spacer size");
    }
    fput(vm, self, NJ_C_SPACER, "spW", D_INT, minw);
    fput(vm, self, NJ_C_SPACER, "spH", D_INT, minh);
    fput(vm, self, NJ_C_ITEM, "itPrefW", D_INT, minw);
    fput(vm, self, NJ_C_ITEM, "itPrefH", D_INT, minh);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(spacer_setMinimumSize)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = NJ_ARG_INT(args, 0);
    nj_s4 h = NJ_ARG_INT(args, 1);

    if (w < 0 || h < 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "negative spacer size");
    }
    fput(vm, self, NJ_C_SPACER, "spW", D_INT, w);
    fput(vm, self, NJ_C_SPACER, "spH", D_INT, h);
    fput(vm, self, NJ_C_ITEM, "itPrefW", D_INT, w);
    fput(vm, self, NJ_C_ITEM, "itPrefH", D_INT, h);
    return NJ_OK;
}

NJFN(spacer_njHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 h = fget(vm, self, NJ_C_SPACER, "spH", D_INT);
    ret->i = h;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* ImageItem                                                           */
/* ------------------------------------------------------------------ */
/* ImageItem(String label, Image img, int layout, String altText) */
NJFN(ii_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);
    nj_ref img = NJ_ARG_REF(args, 1);
    nj_s4 layout = NJ_ARG_INT(args, 2);
    nj_ref alt = NJ_ARG_REF(args, 3);

    (void)item_init(vm, th, args, ret);
    if (!item_layout_valid(layout)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException", "unknown layout directives");
    }
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, label);
    rput(vm, self, NJ_C_IMAGEITEM, "iiImage", D_IMAGE, img);
    rput(vm, self, NJ_C_IMAGEITEM, "iiAlt", D_STR, alt);
    fput(vm, self, NJ_C_IMAGEITEM, "iiLayout", D_INT, layout);
    fput(vm, self, NJ_C_ITEM, "itLayout", D_INT, layout);
    rput(vm, self, NJ_C_IMAGEITEM, "iiAlt2", D_STR, NULL);
    /* -1: no explicit appearance mode, so getAppearanceMode() derives it from
     * the layout directives the way it always has. */
    fput(vm, self, NJ_C_IMAGEITEM, "iiAppearance", D_INT, -1);
    rput(vm, self, NJ_C_ITEM, "itImage", D_IMAGE, img);
    return vm->exception ? NJ_ERR : NJ_OK;
}

/*
 * ImageItem(String label, Image img, int layout, String altText,
 *           int appearanceMode)
 *   args: [0] label, [1] img, [2] layout, [3] altText, [4] appearanceMode
 * PLAIN / HYPERLINK / BUTTON (= 0 / 1 / 2, the values StringItem declares).
 */
NJFN(ii_init_app)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);
    nj_ref img = NJ_ARG_REF(args, 1);
    nj_s4 layout = NJ_ARG_INT(args, 2);
    nj_ref alt = NJ_ARG_REF(args, 3);
    nj_s4 mode = NJ_ARG_INT(args, 4);

    (void)item_init(vm, th, args, ret);
    if (!item_layout_valid(layout)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException", "unknown layout directives");
    }
    if (mode < 0 || mode > 2) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown appearance mode");
    }
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, label);
    rput(vm, self, NJ_C_IMAGEITEM, "iiImage", D_IMAGE, img);
    rput(vm, self, NJ_C_IMAGEITEM, "iiAlt", D_STR, alt);
    fput(vm, self, NJ_C_IMAGEITEM, "iiLayout", D_INT, layout);
    fput(vm, self, NJ_C_ITEM, "itLayout", D_INT, layout);
    rput(vm, self, NJ_C_IMAGEITEM, "iiAlt2", D_STR, NULL);
    fput(vm, self, NJ_C_IMAGEITEM, "iiAppearance", D_INT, mode);
    rput(vm, self, NJ_C_ITEM, "itImage", D_IMAGE, img);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(ii_getImage)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_IMAGEITEM, "iiImage", D_IMAGE);
    return NJ_OK;
}

NJFN(ii_setImage)
{
    nj_ref self = NJ_THIS(args);
    nj_ref img = NJ_ARG_REF(args, 0);
    rput(vm, self, NJ_C_IMAGEITEM, "iiImage", D_IMAGE, img);
    rput(vm, self, NJ_C_ITEM, "itImage", D_IMAGE, img);
    return NJ_OK;
}

NJFN(ii_getAltText)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_IMAGEITEM, "iiAlt", D_STR);
    return NJ_OK;
}

NJFN(ii_setAltText)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    rput(vm, self, NJ_C_IMAGEITEM, "iiAlt", D_STR, s);
    return NJ_OK;
}

NJFN(ii_setLayout)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 l = NJ_ARG_INT(args, 0);
    if (!item_layout_valid(l)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown layout directives");
    }
    fput(vm, self, NJ_C_IMAGEITEM, "iiLayout", D_INT, l);
    fput(vm, self, NJ_C_ITEM, "itLayout", D_INT, l);
    return NJ_OK;
}

NJFN(ii_getAppearanceMode)
{
    nj_s4 a = fget(vm, NJ_THIS(args), NJ_C_IMAGEITEM, "iiAppearance", D_INT);

    if (a >= 0) {
        ret->i = a;
        return NJ_OK;
    }
    /* Built through the four-argument constructor: the appearance follows the
     * layout directives, which is what this method has always answered. */
    a = fget(vm, NJ_THIS(args), NJ_C_IMAGEITEM, "iiLayout", D_INT);
    ret->i = (a == 1) ? 1 : ((a == 2) ? 2 : 0);
    return NJ_OK;
}

NJFN(ii_njText)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_IMAGEITEM, "iiAlt", D_STR);
    return NJ_OK;
}

NJFN(ii_njHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_ref img = rget(vm, self, NJ_C_IMAGEITEM, "iiImage", D_IMAGE);
    int h = 0;
    const nj_font *f = nj_midp_font_for(vm, NULL);

    if (img) {
        (void)img_dims(vm, img, NULL, &h);
    }
    if (h <= 0) {
        h = f ? f->height + 2 : UI_ITEM_H;
    }
    ret->i = h;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* Gauge                                                               */
/* ------------------------------------------------------------------ */
NJFN(gauge_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);
    nj_s4 interactive = NJ_ARG_INT(args, 1);
    nj_s4 max = NJ_ARG_INT(args, 2);
    nj_s4 initial = NJ_ARG_INT(args, 3);

    (void)item_init(vm, th, args, ret);
    if (max <= 0 && (interactive || max != -1)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "invalid maximum value");
    }
    if (max == -1 && (initial < 0 || initial > 3)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "invalid indefinite gauge state");
    }
    if (max > 0) {
        if (initial < 0) initial = 0;
        if (initial > max) initial = max;
    }
    rput(vm, self, NJ_C_GAUGE, "gaLabel", D_STR, label);
    fput(vm, self, NJ_C_GAUGE, "gaInteractive", D_BOOL, interactive ? 1 : 0);
    fput(vm, self, NJ_C_GAUGE, "gaMax", D_INT, max);
    fput(vm, self, NJ_C_GAUGE, "gaValue", D_INT, initial);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(gauge_setValue)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 v = NJ_ARG_INT(args, 0);

    nj_s4 max = fget(vm, self, NJ_C_GAUGE, "gaMax", D_INT);

    /* Interaction controls user input, not application updates. Definite
     * gauges clamp to their range; indefinite gauges accept states 0..3. */
    if (max == -1) {
        if (v < 0 || v > 3) {
            return nj_throw(vm, "java/lang/IllegalArgumentException",
                            "invalid indefinite gauge state");
        }
    } else {
        if (v < 0) v = 0;
        if (v > max) v = max;
    }
    fput(vm, self, NJ_C_GAUGE, "gaValue", D_INT, v);
    nj_midp_repaint(vm);
    return NJ_OK;
}

NJFN(gauge_getValue)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_GAUGE, "gaValue", D_INT);
    return NJ_OK;
}

NJFN(gauge_setMaxValue)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 max = NJ_ARG_INT(args, 0);

    nj_s4 oldmax = fget(vm, self, NJ_C_GAUGE, "gaMax", D_INT);
    nj_s4 v = fget(vm, self, NJ_C_GAUGE, "gaValue", D_INT);
    if (max <= 0 && (max != -1 ||
        fget(vm, self, NJ_C_GAUGE, "gaInteractive", D_BOOL))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "invalid maximum value");
    }
    if ((oldmax == -1) != (max == -1)) v = 0;
    else if (max > 0 && v > max) v = max;
    fput(vm, self, NJ_C_GAUGE, "gaMax", D_INT, max);
    fput(vm, self, NJ_C_GAUGE, "gaValue", D_INT, v);
    nj_midp_repaint(vm);
    return NJ_OK;
}

NJFN(gauge_getMaxValue)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_GAUGE, "gaMax", D_INT);
    return NJ_OK;
}

NJFN(gauge_isInteractive)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_GAUGE, "gaInteractive", D_BOOL) ? 1 : 0;
    return NJ_OK;
}

NJFN(gauge_njText)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = rget(vm, self, NJ_C_GAUGE, "gaLabel", D_STR);
    nj_s4 v = fget(vm, self, NJ_C_GAUGE, "gaValue", D_INT);
    nj_s4 max = fget(vm, self, NJ_C_GAUGE, "gaMax", D_INT);
    char buf[48];
    int n = 0;
    if (label && nj_string_len(label) == 0u) {
        label = NULL;
    }
    if (label) {
        int i;
        nj_u4 ln = nj_string_len(label);
        for (i = 0; (nj_u4)i < ln && n < 30; i++) {
            buf[n++] = (char)(nj_string_chars(label)[i] & 0x7F);
        }
        buf[n++] = ' ';
    }
    buf[n++] = '[';
    {
        nj_s4 i;
        int cells = 10;
        nj_s4 filled = (max > 0) ? (v * cells / max) : 0;
        for (i = 0; i < cells && n < 44; i++) {
            buf[n++] = (i < filled) ? '#' : '-';
        }
    }
    buf[n++] = ']';
    buf[n] = '\0';
    ret->r = nj_string_new_n(vm, buf, n);
    return ret->r ? NJ_OK : nj_throw_oom(vm);
}

NJFN(gauge_njHeight)
{
    const nj_font *f = nj_midp_font_for(vm, NULL);
    NJ_UNUSED(args);
    ret->i = (f ? f->height : 11) + 2;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* TextField                                                           */
/* ------------------------------------------------------------------ */
/*
 * The MIDP constraint *values* are not in the order the names are usually
 * listed: ANY=0, EMAILADDR=1, NUMERIC=2, PHONENUMBER=3, URL=4, DECIMAL=5.
 * Getting this order wrong silently swaps URL and PHONENUMBER, which rejects
 * perfectly ordinary text.
 */
static int tf_is_valid_char(nj_s4 constraints, nj_u2 ch)
{
    nj_s4 kind = constraints & 0xFFFF;
    int ascii_printable = (ch >= 0x20u && ch < 0x7Fu);

    switch ((int)kind) {
    case 1:   /* EMAILADDR */
    case 4:   /* URL */
        return ascii_printable && ch != ' ';
    case 2:   /* NUMERIC */
        return (ch >= '0' && ch <= '9');
    case 3:   /* PHONENUMBER */
        return (ch >= '0' && ch <= '9') || ch == '+' || ch == '*' ||
               ch == '#' || ch == 'p' || ch == 'w' || ch == ' ';
    case 5:   /* DECIMAL */
        return (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
    default:  /* ANY and the flag bits */
        return 1;
    }
}

static int tf_allowed(nj_s4 constraints, const nj_u2 *s, int n)
{
    int i, dots = 0;
    int kind = constraints & 0xFFFF;

    for (i = 0; i < n; i++) {
        if (!tf_is_valid_char(constraints, s[i])) { return 0; }
        if ((kind == 2 || kind == 5) && s[i] == '-' && i != 0) { return 0; }
        if (kind == 5 && s[i] == '.' && ++dots > 1) { return 0; }
    }
    return 1;
}

/* Height in pixels for `n` characters at `width` pixels per line. */
static int text_height_for(nj_vm *vm, nj_ref str, int width, const nj_font *f)
{
    int lh = f ? f->height + 2 : UI_ITEM_H;
    NJ_UNUSED(vm);
    if (!str || width <= 0) {
        return lh;
    }
    {
        int lines = 1;
        int w = 0;
        nj_u4 i;
        for (i = 0u; i < nj_string_len(str); i++) {
            int cw = nj_font_char_width(f, nj_string_chars(str)[i]);
            if (w + cw > width) {
                lines++;
                w = 0;
            }
            w += cw;
        }
        return lines * lh;
    }
}

/*
 * MIDP 2.0 documents the initial contents of both TextBox and TextField as
 * "the text content, or null if the text is empty".  三国杀2．2美化版_1347
 * builds its user-creation TextBox with a null text and used to die with
 * NullPointerException in lk.<init> before the first frame was painted.
 */
static nj_ref text_or_empty(nj_vm *vm, nj_ref text)
{
    if (text) {
        return text;
    }
    return nj_string_new_n(vm, "", 0);
}

NJFN(tf_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref label = NJ_ARG_REF(args, 0);
    nj_ref text = NJ_ARG_REF(args, 1);
    nj_s4 max = NJ_ARG_INT(args, 2);
    nj_s4 constraints = NJ_ARG_INT(args, 3);
    nj_ref chars;

    (void)item_init(vm, th, args, ret);
    text = text_or_empty(vm, text);
    if (!text) {
        return nj_throw_oom(vm);
    }
    if (max <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "maxSize must be positive");
    }
    if ((constraints & 0xFFFF) > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown constraints");
    }
    if (nj_string_len(text) > (nj_u4)max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "initial text longer than maxSize");
    }
    if (!tf_allowed(constraints, nj_string_chars(text),
                    (int)nj_string_len(text))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "initial text violates the constraints");
    }
    chars = nj_char_array_new(vm, (nj_u4)max);
    if (!chars) {
        return nj_throw_oom(vm);
    }
    if (nj_string_len(text) > 0u) {
        memcpy(chars->u.bytes, nj_string_chars(text),
               (nj_size)nj_string_len(text) * sizeof(nj_u2));
    }
    rput(vm, self, NJ_C_TEXTFIELD, "tfLabel", D_STR, label);
    rput(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR, text);
    rput(vm, self, NJ_C_TEXTFIELD, "tfChars", D_CHARR, chars);
    fput(vm, self, NJ_C_TEXTFIELD, "tfMax", D_INT, max);
    fput(vm, self, NJ_C_TEXTFIELD, "tfConstraints", D_INT, constraints);
    fput(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT,
         (nj_s4)nj_string_len(text));
    fput(vm, self, NJ_C_TEXTFIELD, "tfSelChar", D_INT, 0);
    fput(vm, self, NJ_C_TEXTFIELD, "tfInputMode", D_INT, -1);
    rput(vm, self, NJ_C_TEXTFIELD, "tfInputModeName", D_STR, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

/* Rebuild tfText/tfChars after any edit. */
static nj_status tf_sync(nj_vm *vm, nj_ref self, const nj_u2 *s, int n)
{
    nj_ref chars = rget(vm, self, NJ_C_TEXTFIELD, "tfChars", D_CHARR);
    nj_ref str;

    if (!chars || (nj_u4)n > chars->length) {
        return NJ_OK;
    }
    if (n > 0) {
        memcpy(chars->u.bytes, s, (nj_size)n * sizeof(nj_u2));
    }
    if ((nj_u4)n < chars->length) {
        memset((nj_u2 *)chars->u.bytes + n, 0,
               (nj_size)(chars->length - (nj_u4)n) * sizeof(nj_u2));
    }
    str = nj_new_string_utf16(vm, s, n);
    if (!str) {
        return nj_throw_oom(vm);
    }
    rput(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR, str);
    return NJ_OK;
}

NJFN(tf_getString)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfText", D_STR);
    return NJ_OK;
}

NJFN(tf_setString)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 max = fget(vm, self, NJ_C_TEXTFIELD, "tfMax", D_INT);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if ((nj_s4)nj_string_len(s) > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTFIELD, "tfConstraints", D_INT),
                    nj_string_chars(s), (int)nj_string_len(s))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    if (tf_sync(vm, self, nj_string_chars(s), (int)nj_string_len(s)) != NJ_OK) {
        return NJ_ERR;
    }
    fput(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT,
         (nj_s4)nj_string_len(s));
    item_state_changed(vm, self);
    return NJ_OK;
}

/* getChars(char[]) returns the number of characters copied (MIDP). */
NJFN(tf_getChars)
{
    nj_ref self = NJ_THIS(args);
    nj_ref dst = NJ_ARG_REF(args, 0);
    nj_ref src = rget(vm, self, NJ_C_TEXTFIELD, "tfChars", D_CHARR);
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);
    nj_u4 n = 0u;

    if (!dst) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (src && text) {
        n = nj_string_len(text);
        if (n > dst->length) {
            n = dst->length;
        }
        if (n > 0u) {
            memcpy(dst->u.bytes, src->u.bytes, (nj_size)n * sizeof(nj_u2));
        }
    }
    ret->i = (nj_s4)n;
    return NJ_OK;
}

NJFN(tf_setChars)
{
    nj_ref self = NJ_THIS(args);
    nj_ref src = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 max = fget(vm, self, NJ_C_TEXTFIELD, "tfMax", D_INT);

    if (!src) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > src->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (len > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTFIELD, "tfConstraints", D_INT),
                    (const nj_u2 *)src->u.bytes + off, (int)len)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    if (tf_sync(vm, self, (const nj_u2 *)src->u.bytes + off, (int)len) != NJ_OK) {
        return NJ_ERR;
    }
    fput(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT, len);
    item_state_changed(vm, self);
    return NJ_OK;
}

NJFN(tf_size)
{
    nj_ref s = rget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfText", D_STR);
    ret->i = s ? (nj_s4)nj_string_len(s) : 0;
    return NJ_OK;
}

NJFN(tf_getMaxSize)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfMax", D_INT);
    return NJ_OK;
}

NJFN(tf_setMaxSize)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 max = NJ_ARG_INT(args, 0);
    nj_ref chars;
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);

    if (max <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "maxSize must be positive");
    }
    if (text && (nj_s4)nj_string_len(text) > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than the new maxSize");
    }
    chars = nj_char_array_new(vm, (nj_u4)max);
    if (!chars) {
        return nj_throw_oom(vm);
    }
    if (text && nj_string_len(text) > 0u) {
        memcpy(chars->u.bytes, nj_string_chars(text),
               (nj_size)nj_string_len(text) * sizeof(nj_u2));
    }
    rput(vm, self, NJ_C_TEXTFIELD, "tfChars", D_CHARR, chars);
    fput(vm, self, NJ_C_TEXTFIELD, "tfMax", D_INT, max);
    ret->i = max;
    return NJ_OK;
}

NJFN(tf_getConstraints)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfConstraints", D_INT);
    return NJ_OK;
}

NJFN(tf_setConstraints)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 c = NJ_ARG_INT(args, 0);
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);

    if ((c & 0xFFFF) > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown constraints");
    }
    if (text && !tf_allowed(c, nj_string_chars(text),
                            (int)nj_string_len(text))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "current text violates the new constraints");
    }
    fput(vm, self, NJ_C_TEXTFIELD, "tfConstraints", D_INT, c);
    return NJ_OK;
}

NJFN(tf_setInitialInputMode)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException",
                        "input mode is null");
    }
    rput(vm, self, NJ_C_TEXTFIELD, "tfInputModeName", D_STR, s);
    return NJ_OK;
}

NJFN(tf_getInitialInputMode)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfInputModeName", D_STR);
    return NJ_OK;
}

static nj_status tf_insert_on(nj_vm *vm, nj_ref self, nj_value *args)
{
    nj_ref src = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 at = NJ_ARG_INT(args, 3);
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);
    const nj_u2 *srcp = (const nj_u2 *)src->u.bytes;
    nj_s4 cur = text ? (nj_s4)nj_string_len(text) : 0;
    nj_s4 max = fget(vm, self, NJ_C_TEXTFIELD, "tfMax", D_INT);
    nj_u2 *buf;

    if (!src) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (src->kind == NJ_OBJ_STRING) {
        srcp = nj_string_chars(src);
        if (off < 0 || len < 0 || (nj_u4)(off + len) > nj_string_len(src)) {
            return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
        }
    } else if (off < 0 || len < 0 || (nj_u4)(off + len) > src->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (at < 0 || at > cur) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    if (cur + len > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTFIELD, "tfConstraints", D_INT),
                    srcp + off, (int)len)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    buf = (nj_u2 *)nj_host_alloc(vm, ((nj_size)cur + (nj_size)len + 1u) *
                                     sizeof(nj_u2));
    if (!buf) {
        return nj_throw_oom(vm);
    }
    if (cur > 0) {
        memcpy(buf, nj_string_chars(text), (nj_size)at * sizeof(nj_u2));
    }
    memcpy(buf + at, srcp + off, (nj_size)len * sizeof(nj_u2));
    if (cur > at) {
        memcpy(buf + at + len, nj_string_chars(text) + at,
               (nj_size)(cur - at) * sizeof(nj_u2));
    }
    {
        nj_status st = tf_sync(vm, self, buf, (int)(cur + len));
        nj_host_free(vm, buf);
        if (st != NJ_OK) {
            return st;
        }
    }
    fput(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT, at + len);
    return NJ_OK;
}

NJFN(tf_insert)
{
    return tf_insert_on(vm, NJ_THIS(args), args);
}

/* insert(String src, int position) - the MIDP 2.0 String overload. */
NJFN(tf_insert_str)
{
    nj_ref str = NJ_ARG_REF(args, 0);
    nj_s4 at = NJ_ARG_INT(args, 1);
    nj_value a[4];

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    a[0].r = str;
    a[1].i = 0;
    a[2].i = (nj_s4)nj_string_len(str);
    a[3].i = at;
    return tf_insert_on(vm, NJ_THIS(args), a);
}

NJFN(tf_delete)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 off = NJ_ARG_INT(args, 0);
    nj_s4 len = NJ_ARG_INT(args, 1);
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);
    nj_s4 cur = text ? (nj_s4)nj_string_len(text) : 0;
    nj_u2 *buf;

    if (off < 0 || len < 0 || off + len > cur) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    if (len == 0) {
        return NJ_OK;
    }
    buf = (nj_u2 *)nj_host_alloc(vm, ((nj_size)cur + 1u) * sizeof(nj_u2));
    if (!buf) {
        return nj_throw_oom(vm);
    }
    if (off > 0) {
        memcpy(buf, nj_string_chars(text), (nj_size)off * sizeof(nj_u2));
    }
    if (cur > off + len) {
        memcpy(buf + off, nj_string_chars(text) + off + len,
               (nj_size)(cur - off - len) * sizeof(nj_u2));
    }
    {
        nj_status st = tf_sync(vm, self, buf, (int)(cur - len));
        nj_host_free(vm, buf);
        if (st != NJ_OK) {
            return st;
        }
    }
    if (fget(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT) > off) {
        fput(vm, self, NJ_C_TEXTFIELD, "tfCursor", D_INT, off);
    }
    return NJ_OK;
}

NJFN(tf_njText)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfText", D_STR);
    return NJ_OK;
}

/* TextField.getCaretPosition(): the same insertion point, from tfCursor. */
NJFN(tf_getCaretPosition)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTFIELD, "tfCursor", D_INT);
    return NJ_OK;
}

NJFN(tf_njHeight)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 w = NJ_ARG_INT(args, 0);
    nj_ref text = rget(vm, self, NJ_C_TEXTFIELD, "tfText", D_STR);
    nj_s4 pref = fget(vm, self, NJ_C_ITEM, "itPrefH", D_INT);
    const nj_font *f = nj_midp_font_for(vm, NULL);

    if (pref > 0) {
        ret->i = pref;
        return NJ_OK;
    }
    ret->i = text_height_for(vm, text, (int)w, f);
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* ChoiceGroup                                                         */
/* ------------------------------------------------------------------ */
/*
 * A ChoiceGroup keeps three parallel arrays (text, image, selected flag) plus
 * the element count and the cursor.  The contract of nj_midp.h says nothing
 * about them, so the names are local to this file - but they are ordinary Java
 * fields, so the GC keeps them alive and there is no side table.
 */
static nj_status cg_append_common(nj_vm *vm, nj_ref self, nj_ref str,
                                  nj_ref img);

/* ChoiceGroup(String label, int choiceType) */
static nj_status cg_init_common(nj_vm *vm, nj_ref self, nj_value *args,
                                nj_s4 type)
{
    nj_ref label = NJ_ARG_REF(args, 0);

    item_init_on(vm, self);
    /* ChoiceGroup accepts EXCLUSIVE, MULTIPLE and (MIDP 2.0) POPUP; IMPLICIT
     * is a List-only mode and a real handset rejects it here.  BT INFOx calls
     * `new ChoiceGroup(label, Choice.POPUP)` with the literal 4. */
    if (type != NJ_CHOICE_EXCLUSIVE && type != NJ_CHOICE_MULTIPLE &&
        type != NJ_CHOICE_POPUP) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "choice type must be EXCLUSIVE, MULTIPLE or POPUP");
    }
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, label);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT, type);
    rput(vm, self, NJ_C_CHOICEGROUP, "cgLabel", D_STR, label);
    rput(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR, NULL);
    rput(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR, NULL);
    rput(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z", NULL);
    rput(vm, self, NJ_C_CHOICEGROUP, "cgFont", D_FONT, NULL);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT, 0);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, -1);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgFit", D_INT, 0);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(cg_init)
{
    return cg_init_common(vm, NJ_THIS(args), args, NJ_ARG_INT(args, 1));
}

/* ChoiceGroup(String label, int type, String[] strings, Image[] images) */
NJFN(cg_init_arrays)
{
    nj_ref self = NJ_THIS(args);
    nj_ref strs = NJ_ARG_REF(args, 2);
    nj_ref imgs = NJ_ARG_REF(args, 3);
    nj_u4 i;

    if (cg_init_common(vm, self, args, NJ_ARG_INT(args, 1)) != NJ_OK) {
        return NJ_ERR;
    }
    /*
     * The image array is optional: MIDP says the constructor throws
     * NullPointerException when stringElements is null, and says nothing of the
     * kind about imageElements ("may be null" - a list without pictures).  A
     * title that passes null images used to die here before its first frame.
     */
    if (!strs) {
        return nj_throw(vm, "java/lang/NullPointerException",
                        "strings must not be null");
    }
    if (imgs && strs->length != imgs->length) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "strings and images differ in length");
    }
    for (i = 0u; i < strs->length; i++) {
        nj_ref str = nj_array_get_ref(strs, i);
        if (!str) {
            return nj_throw(vm, "java/lang/NullPointerException",
                            "element is null");
        }
        if (cg_append_common(vm, self, str,
                             imgs ? nj_array_get_ref(imgs, i) : NULL) != NJ_OK) {
            return NJ_ERR;
        }
    }
    return NJ_OK;
}

/* Grow the three parallel arrays so that `need` elements fit. */
static nj_status cg_ensure(nj_vm *vm, nj_ref self, int need)
{
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_ref imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_u4 cur = strs ? strs->length : 0u;

    if ((nj_u4)need <= cur && strs && imgs && sels) {
        return NJ_OK;
    }
    {
        nj_u4 cap = cur ? cur : 4u;
        nj_ref ns, ni, nf;
        nj_u4 i;
        while (cap < (nj_u4)need) {
            cap *= 2u;
        }
        ns = nj_object_array_new(vm, "java/lang/String", cap);
        ni = nj_object_array_new(vm, NJ_C_IMAGE, cap);
        nf = nj_new_array(vm, NULL, cap, NJ_ARRAY_T_BOOLEAN);
        if (!ns || !ni || !nf) {
            return nj_throw_oom(vm);
        }
        for (i = 0u; i < cur; i++) {
            if (strs) { nj_array_set_ref(ns, i, nj_array_get_ref(strs, i)); }
            if (imgs) { nj_array_set_ref(ni, i, nj_array_get_ref(imgs, i)); }
            if (sels) { nf->u.bytes[i] = sels->u.bytes[i]; }
        }
        rput(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR, ns);
        rput(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR, ni);
        rput(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z", nf);
    }
    return NJ_OK;
}

/* Move every element from `from` to the end one slot right (or left). */
static void cg_shift(nj_vm *vm, nj_ref self, int from, int to)
{
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_ref imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    int i;

    if (!strs || !imgs || !sels || from == to) {
        return;
    }
    if (to > from) {
        for (i = n - 1; i >= from; i--) {
            nj_array_set_ref(strs, (nj_u4)(i + 1), nj_array_get_ref(strs, (nj_u4)i));
            nj_array_set_ref(imgs, (nj_u4)(i + 1), nj_array_get_ref(imgs, (nj_u4)i));
            sels->u.bytes[i + 1] = sels->u.bytes[i];
        }
    } else {
        for (i = from; i < n; i++) {
            nj_array_set_ref(strs, (nj_u4)(i - 1), nj_array_get_ref(strs, (nj_u4)i));
            nj_array_set_ref(imgs, (nj_u4)(i - 1), nj_array_get_ref(imgs, (nj_u4)i));
            sels->u.bytes[i - 1] = sels->u.bytes[i];
        }
        sels->u.bytes[n - 1] = 0;
    }
}

static nj_status cg_append_common(nj_vm *vm, nj_ref self, nj_ref str,
                                  nj_ref img)
{
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_ref strs;
    nj_ref imgs;

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (img && !fget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z")) {
        /* nothing: ensure() allocates below */
    }
    if (img && fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) == 3) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "IMPLICIT ChoiceGroup cannot hold images");
    }
    if (cg_ensure(vm, self, (int)n + 1) != NJ_OK) {
        return NJ_ERR;
    }
    strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_array_set_ref(strs, (nj_u4)n, str);
    nj_array_set_ref(imgs, (nj_u4)n, img);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT, n + 1);
    if (fget(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT) < 0) {
        fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, 0);
    }
    /* MIDP: in an EXCLUSIVE or IMPLICIT group the first element is selected. */
    if (n == 0 && fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) !=
                  NJ_CHOICE_MULTIPLE) {
        nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
        if (sels && sels->length > 0u) {
            sels->u.bytes[0] = 1;
        }
        fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, 0);
    }
    return NJ_OK;
}

static nj_status cg_append_result(nj_vm *vm, nj_ref self, nj_ref str,
                                 nj_ref img, nj_value *ret)
{
    nj_status st = cg_append_common(vm, self, str, img);
    if (st != NJ_OK) {
        return st;
    }
    ret->i = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(cg_append)
{
    return cg_append_result(vm, NJ_THIS(args), NJ_ARG_REF(args, 0), NULL, ret);
}

/* append(String, Image) exists with an int result (MIDP) and a void result
 * (the compile stubs); both are declared and bound to this native. */
NJFN(cg_append_img)
{
    return cg_append_result(vm, NJ_THIS(args), NJ_ARG_REF(args, 0),
                            NJ_ARG_REF(args, 1), ret);
}

static nj_status cg_insert_common(nj_vm *vm, nj_ref self, nj_s4 at, nj_ref str,
                                  nj_ref img)
{
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_ref strs;
    nj_ref imgs;

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (at < 0 || at > n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    if (img && fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) == 3) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "IMPLICIT ChoiceGroup cannot hold images");
    }
    if (cg_ensure(vm, self, (int)n + 1) != NJ_OK) {
        return NJ_ERR;
    }
    cg_shift(vm, self, (int)at, (int)at + 1);
    strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_array_set_ref(strs, (nj_u4)at, str);
    nj_array_set_ref(imgs, (nj_u4)at, img);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT, n + 1);
    if (fget(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT) < 0) {
        fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, 0);
    }
    return NJ_OK;
}

NJFN(cg_insert)
{
    return cg_insert_common(vm, NJ_THIS(args), NJ_ARG_INT(args, 0),
                            NJ_ARG_REF(args, 1), NULL);
}

NJFN(cg_insert_img)
{
    return cg_insert_common(vm, NJ_THIS(args), NJ_ARG_INT(args, 0),
                            NJ_ARG_REF(args, 1), NJ_ARG_REF(args, 2));
}

/* set(int index, String text, Image image) */
NJFN(cg_set)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref str = NJ_ARG_REF(args, 1);
    nj_ref img = NJ_ARG_REF(args, 2);
    nj_ref strs;
    nj_ref imgs;
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (at < 0 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    if (img && fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) ==
               NJ_CHOICE_IMPLICIT) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "IMPLICIT ChoiceGroup cannot hold images");
    }
    strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    if (!strs || !imgs || (nj_u4)at >= strs->length) {
        return NJ_OK;
    }
    nj_array_set_ref(strs, (nj_u4)at, str);
    nj_array_set_ref(imgs, (nj_u4)at, img);
    return NJ_OK;
}

NJFN(cg_delete)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < 0 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    cg_shift(vm, self, (int)at + 1, (int)at);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT, n - 1);
    if (fget(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT) >= n - 1) {
        fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, n - 2);
    }
    return NJ_OK;
}

NJFN(cg_deleteAll)
{
    nj_ref self = NJ_THIS(args);
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_ref imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_u4 i;

    if (strs) {
        for (i = 0u; i < strs->length; i++) {
            nj_array_set_ref(strs, i, NULL);
        }
    }
    if (imgs) {
        for (i = 0u; i < imgs->length; i++) {
            nj_array_set_ref(imgs, i, NULL);
        }
    }
    if (sels) {
        memset(sels->u.bytes, 0, sels->length);
    }
    fput(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT, 0);
    fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, -1);
    return NJ_OK;
}

NJFN(cg_size)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_CHOICEGROUP, "cgCount", D_INT);
    return NJ_OK;
}

NJFN(cg_getString)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < 0 || at >= n || !strs || (nj_u4)at >= strs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = nj_array_get_ref(strs, (nj_u4)at);
    return NJ_OK;
}

NJFN(cg_setString)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref s = NJ_ARG_REF(args, 1);
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (at < 0 || at >= n || !strs || (nj_u4)at >= strs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    nj_array_set_ref(strs, (nj_u4)at, s);
    return NJ_OK;
}

NJFN(cg_getImage)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < 0 || at >= n || !imgs || (nj_u4)at >= imgs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = nj_array_get_ref(imgs, (nj_u4)at);
    return NJ_OK;
}

NJFN(cg_setImage)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref img = NJ_ARG_REF(args, 1);
    nj_ref imgs = rget(vm, self, NJ_C_CHOICEGROUP, "cgImages", D_IMGARR);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < 0 || at >= n || !imgs || (nj_u4)at >= imgs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    nj_array_set_ref(imgs, (nj_u4)at, img);
    return NJ_OK;
}

NJFN(cg_isSelected)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < 0 || at >= n || !sels || (nj_u4)at >= sels->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->i = sels->u.bytes[at] ? 1 : 0;
    return NJ_OK;
}

static nj_status cg_set_selected(nj_vm *vm, nj_ref self, nj_s4 at, int on)
{
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_s4 type;

    if (at < 0 || at >= n || !sels || (nj_u4)at >= sels->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    type = fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT);
    if (type == NJ_CHOICE_EXCLUSIVE || type == NJ_CHOICE_POPUP) {
        nj_u4 i;
        for (i = 0u; i < sels->length; i++) {
            sels->u.bytes[i] = 0;
        }
        sels->u.bytes[at] = 1;
    } else if (type == NJ_CHOICE_IMPLICIT && !on) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "cannot deselect an IMPLICIT element");
    } else {
        sels->u.bytes[at] = on ? 1 : 0;
    }
    fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, at);
    return NJ_OK;
}

NJFN(cg_setSelectedIndex)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_status st = cg_set_selected(vm, self, at, 1);
    if (st != NJ_OK) {
        return st;
    }
    item_state_changed(vm, self);
    return NJ_OK;
}

/* setSelectedIndex(int index, boolean selected) */
NJFN(cg_setSelectedIndex2)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 on = NJ_ARG_INT(args, 1) ? 1 : 0;
    nj_status st = cg_set_selected(vm, self, at, on);
    if (st != NJ_OK) {
        return st;
    }
    item_state_changed(vm, self);
    return NJ_OK;
}

NJFN(cg_setSelectedFlags)
{
    nj_ref self = NJ_THIS(args);
    nj_ref flags = NJ_ARG_REF(args, 0);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_s4 type = fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT);
    nj_u4 i;
    int first = -1;

    if (!flags) {
        return nj_throw(vm, "java/lang/NullPointerException", "flags is null");
    }
    if (!sels) {
        return NJ_OK;
    }
    for (i = 0u; i < (nj_u4)n && i < sels->length; i++) {
        int on = (i < flags->length) ? (flags->u.bytes[i] ? 1 : 0) : 0;
        sels->u.bytes[i] = (nj_u1)on;
        if (on && first < 0) {
            first = (int)i;
        }
        if (on && (type == NJ_CHOICE_EXCLUSIVE || type == NJ_CHOICE_POPUP)) {
            nj_u4 k;
            for (k = 0u; k < sels->length; k++) {
                sels->u.bytes[k] = 0;
            }
            sels->u.bytes[i] = 1;
            first = (int)i;
            break;
        }
        if (on && type == NJ_CHOICE_IMPLICIT) {
            nj_u4 k;
            for (k = 0u; k < sels->length; k++) {
                sels->u.bytes[k] = 0;
            }
            sels->u.bytes[i] = 1;
            first = (int)i;
            break;
        }
    }
    fput(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT, first);
    return NJ_OK;
}

NJFN(cg_getSelectedFlags)
{
    nj_ref self = NJ_THIS(args);
    nj_ref flags = NJ_ARG_REF(args, 0);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_s4 i;
    int count = 0;

    if (!flags) {
        return nj_throw(vm, "java/lang/NullPointerException", "flags is null");
    }
    for (i = 0; i < n; i++) {
        int on = 0;
        if (sels && (nj_u4)i < sels->length) {
            on = sels->u.bytes[i] ? 1 : 0;
        }
        if ((nj_u4)i < flags->length) {
            flags->u.bytes[i] = (nj_u1)on;
        }
        count += on;
    }
    ret->i = count;
    return NJ_OK;
}

NJFN(cg_getSelectedIndex)
{
    nj_ref self = NJ_THIS(args);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_s4 i;

    if ((fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) == NJ_CHOICE_EXCLUSIVE ||
         fget(vm, self, NJ_C_CHOICEGROUP, "cgType", D_INT) == NJ_CHOICE_POPUP) && sels) {
        int count = 0, last = -1;
        for (i = 0; i < n && (nj_u4)i < sels->length; i++) {
            if (sels->u.bytes[i]) { count++; last = (int)i; }
        }
        ret->i = (count == 1) ? last : -1;
        return NJ_OK;
    }
    ret->i = fget(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT);
    return NJ_OK;
}

NJFN(cg_getFitPolicy)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_CHOICEGROUP, "cgFit", D_INT);
    return NJ_OK;
}

NJFN(cg_setFitPolicy)
{
    fput(vm, NJ_THIS(args), NJ_C_CHOICEGROUP, "cgFit", D_INT,
         NJ_ARG_INT(args, 0) ? 1 : 0);
    return NJ_OK;
}

NJFN(cg_setFont)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref f = NJ_ARG_REF(args, 1);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (!f) {
        return nj_throw(vm, "java/lang/NullPointerException", "font is null");
    }
    if (at < -1 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    rput(vm, self, NJ_C_CHOICEGROUP, "cgFont", D_FONT, f);
    return NJ_OK;
}

NJFN(cg_getFont)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);

    if (at < -1 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = rget(vm, self, NJ_C_CHOICEGROUP, "cgFont", D_FONT);
    return NJ_OK;
}

NJFN(cg_njText)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 n = fget(vm, self, NJ_C_CHOICEGROUP, "cgCount", D_INT);
    nj_ref strs = rget(vm, self, NJ_C_CHOICEGROUP, "cgStrings", D_STRARR);
    nj_ref sels = rget(vm, self, NJ_C_CHOICEGROUP, "cgSelected", "[Z");
    nj_s4 idx = fget(vm, self, NJ_C_CHOICEGROUP, "cgIndex", D_INT);
    nj_ref out;
    nj_u2 buf[96];
    int k = 0;
    nj_s4 i;

    if (n <= 0 || !strs) {
        ret->r = NULL;
        return NJ_OK;
    }
    for (i = 0; i < n && k < 80; i++) {
        nj_ref s;
        int mark = 0;
        if ((nj_u4)i >= strs->length) {
            break;
        }
        if (sels && (nj_u4)i < sels->length && sels->u.bytes[i]) {
            mark = 1;
        }
        if (i == idx) {
            buf[k++] = '[';
            buf[k++] = '>';
        } else {
            buf[k++] = ' ';
        }
        buf[k++] = mark ? 'x' : 'o';
        buf[k++] = ' ';
        s = nj_array_get_ref(strs, (nj_u4)i);
        if (s) {
            nj_u4 j;
            nj_u4 sn = nj_string_len(s);
            for (j = 0u; j < sn && k < 80; j++) {
                buf[k++] = nj_string_chars(s)[j];
            }
        }
        if (i != n - 1 && k < 79) {
            buf[k++] = ' ';
            buf[k++] = '|';
            buf[k++] = ' ';
        }
    }
    out = nj_new_string_utf16(vm, buf, k);
    if (!out) {
        return nj_throw_oom(vm);
    }
    ret->r = out;
    return NJ_OK;
}

NJFN(cg_njHeight)
{
    const nj_font *f = nj_midp_font_for(vm, NULL);
    NJ_UNUSED(args);
    ret->i = (f ? f->height : 11) + 2;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* DateField                                                           */
/* ------------------------------------------------------------------ */
/*
 * Fields of a DateField:  dfTime (J, milliseconds since the epoch),
 * dfMode (I: DATE / TIME / DATE_TIME), dfInputMode (I).
 * The textual value is produced here rather than by java.util.Calendar so that
 * the UI keeps working even when a trimmed build leaves Calendar out.
 */
static void df_format(nj_s8 t, nj_s4 mode, char *out, int cap)
{
    nj_s4 days, rem, hh, mm;
    int year = 1970, month = 0, day = 0;
    int n = 0;
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

    if (cap < 24) {
        out[0] = '\0';
        return;
    }
    days = (nj_s4)(t / 86400000);
    rem = (nj_s4)(t % 86400000);
    if (rem < 0) {
        rem += 86400000;
        days -= 1;
    }
    hh = rem / 3600000;
    mm = (rem % 3600000) / 60000;
    while (days < 0) {
        year -= 1;
        days += 365 + ((year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 1 : 0);
    }
    for (;;) {
        int leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 1 : 0;
        int len = 365 + leap;
        if (days < len) {
            break;
        }
        days -= len;
        year++;
    }
    for (month = 0; month < 12; month++) {
        int len = mdays[month] + ((month == 1) ? ((year % 4 == 0 &&
                  (year % 100 != 0 || year % 400 == 0)) ? 1 : 0) : 0);
        if (days < len) {
            break;
        }
        days -= len;
    }
    day = days + 1;
    /* Format YYYY-MM-DD HH:MM (or the part the mode asks for). */
    {
        char tmp[8];
        int k = 0, y = year;
        if (y == 0) { tmp[k++] = '0'; }
        while (y > 0 && k < 6) { tmp[k++] = (char)('0' + y % 10); y /= 10; }
        while (k > 0 && n < cap - 1) { out[n++] = tmp[--k]; }
    }
    if (mode != 1) {
        out[n++] = '-';
        out[n++] = (char)('0' + (month + 1) / 10);
        out[n++] = (char)('0' + (month + 1) % 10);
        out[n++] = '-';
        out[n++] = (char)('0' + day / 10);
        out[n++] = (char)('0' + day % 10);
    }
    if (mode != 0) {
        out[n++] = ' ';
        out[n++] = (char)('0' + (hh / 10) % 10);
        out[n++] = (char)('0' + hh % 10);
        out[n++] = ':';
        out[n++] = (char)('0' + (mm / 10) % 10);
        out[n++] = (char)('0' + mm % 10);
    }
    out[n] = '\0';
}

/* The stored millisecond value (<init> arguments are Date / TimeZone refs). */
static nj_s8 df_millis(nj_vm *vm, nj_ref self)
{
    nj_field *f = fld(vm, NJ_C_DATEFIELD, "dfTime", "J", 0);
    return f ? nj_field_read_long(vm, self, f) : 0;
}

static void df_set_millis(nj_vm *vm, nj_ref self, nj_s8 t)
{
    nj_field *f = fld(vm, NJ_C_DATEFIELD, "dfTime", "J", 0);
    if (f) {
        nj_field_write_long(vm, self, f, t);
    }
}

/* DateField(String label, int mode[, TimeZone zone]) */
static nj_status df_init_common(nj_vm *vm, nj_ref self, nj_value *args,
                                int with_zone)
{
    nj_s4 mode = NJ_ARG_INT(args, 1);

    item_init_on(vm, self);
    if (mode < 1 || mode > 3) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown date field mode");
    }
    rput(vm, self, NJ_C_ITEM, "itLabel", D_STR, NJ_ARG_REF(args, 0));
    rput(vm, self, NJ_C_DATEFIELD, "dfLabel", D_STR, NJ_ARG_REF(args, 0));
    /* MIDP starts a DateField at "now". */
    df_set_millis(vm, self, nj_now_ms(vm));
    fput(vm, self, NJ_C_DATEFIELD, "dfMode", D_INT, mode);
    fput(vm, self, NJ_C_DATEFIELD, "dfInputMode", D_INT, -1);
    rput(vm, self, NJ_C_DATEFIELD, "dfZone", "Ljava/util/TimeZone;",
         with_zone ? NJ_ARG_REF(args, 2) : NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(df_init)
{
    return df_init_common(vm, NJ_THIS(args), args, 0);
}

NJFN(df_init_zone)
{
    return df_init_common(vm, NJ_THIS(args), args, 1);
}

/* getDate()/setDate() speak java.util.Date, as MIDP specifies. */
NJFN(df_getDate)
{
    nj_ref self = NJ_THIS(args);
    nj_ref d = nj_object_new(vm, "java/util/Date");
    nj_value a[2];

    if (!d) {
        return new_failed(vm);
    }
    a[0].j = df_millis(vm, self);
    a[1].bits = 0u;
    if (nj_call_special(vm, d, "java/util/Date", "<init>", "(J)V", a,
                        NULL) != NJ_OK) {
        return NJ_ERR;
    }
    ret->r = d;
    return NJ_OK;
}

NJFN(df_setDate)
{
    nj_ref self = NJ_THIS(args);
    nj_ref d = NJ_ARG_REF(args, 0);
    nj_s8 t = 0;

    if (d) {
        nj_value r;
        r.bits = 0u;
        if (nj_call(vm, d, "java/util/Date", "getTime", "()J", NULL,
                    &r) != NJ_OK) {
            return NJ_ERR;
        }
        t = r.j;
    }
    df_set_millis(vm, self, t);
    item_state_changed(vm, self);
    return NJ_OK;
}

NJFN(df_getTimeZone)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_DATEFIELD, "dfZone",
                  "Ljava/util/TimeZone;");
    return NJ_OK;
}

NJFN(df_setTimeZone)
{
    nj_ref self = NJ_THIS(args);
    rput(vm, self, NJ_C_DATEFIELD, "dfZone", "Ljava/util/TimeZone;",
         NJ_ARG_REF(args, 0));
    item_state_changed(vm, self);
    return NJ_OK;
}

NJFN(df_setInputMode)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 t = NJ_ARG_INT(args, 0);
    if (t != -1) {
        switch (t) {
        case 0: case 1: case 2: case 3: case 4: case 5:
        case 6: case 7: case 8: case 9: case 10:
            break;
        default:
            return nj_throw(vm, "java/lang/IllegalArgumentException",
                            "unknown input mode");
        }
    }
    fput(vm, self, NJ_C_DATEFIELD, "dfInputMode", D_INT, t);
    return NJ_OK;
}

NJFN(df_getInputMode)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_DATEFIELD, "dfInputMode", D_INT);
    return NJ_OK;
}

NJFN(df_njText)
{
    nj_ref self = NJ_THIS(args);
    nj_s8 t = df_millis(vm, self);
    char buf[40];
    df_format(t, fget(vm, self, NJ_C_DATEFIELD, "dfMode", D_INT), buf,
              (int)sizeof(buf));
    ret->r = nj_string_new(vm, buf);
    return ret->r ? NJ_OK : nj_throw_oom(vm);
}

NJFN(df_njHeight)
{
    const nj_font *f = nj_midp_font_for(vm, NULL);
    NJ_UNUSED(args);
    ret->i = (f ? f->height : 11) + 2;
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* Form (List derives from it)                                         */
/* ------------------------------------------------------------------ */
/*
 * A Form is an Item[] plus a count.  Item.s itOwner points back at the Form so
 * that notifyStateChanged() can reach the ItemStateListener.
 */
/* Forward: both Form and List append through the same code path. */
static nj_status form_add_item(nj_vm *vm, nj_ref form, nj_ref item, nj_s4 at);

NJFN(form_init)
{
    nj_ref self = NJ_THIS(args);

    d_init_on(vm, self);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, NJ_ARG_REF(args, 0));
    rput(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR, NULL);
    fput(vm, self, NJ_C_FORM, "fmCount", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmIndex", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmScroll", D_INT, 0);
    rput(vm, self, NJ_C_FORM, "fmItemListener", D_ISL, NULL);
    rput(vm, self, NJ_C_FORM, "fmBuffer", D_IMAGE, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(form_init_items)
{
    nj_ref self = NJ_THIS(args);
    nj_ref items = NJ_ARG_REF(args, 1);
    nj_u4 i;

    if (form_init(vm, th, args, ret) != NJ_OK) {
        return NJ_ERR;
    }
    if (!items) {
        return nj_throw(vm, "java/lang/NullPointerException", "items is null");
    }
    for (i = 0u; i < items->length; i++) {
        nj_ref it = nj_array_get_ref(items, i);
        if (!it) {
            return nj_throw(vm, "java/lang/NullPointerException",
                            "item is null");
        }
        if (form_add_item(vm, self, it, (nj_s4)i) != NJ_OK) {
            return NJ_ERR;
        }
    }
    return NJ_OK;
}

static nj_status form_add_item(nj_vm *vm, nj_ref form, nj_ref item, nj_s4 at)
{
    nj_ref items = rget(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, form, NJ_C_FORM, "fmCount", D_INT);
    nj_s4 i;

    if (!item) {
        return nj_throw(vm, "java/lang/NullPointerException", "item is null");
    }
    if (at < 0 || at > n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    if (!items || (nj_u4)n >= items->length) {
        nj_u4 cap = items ? items->length * 2u : 8u;
        nj_ref ni;
        while (cap < (nj_u4)n + 1u) {
            cap *= 2u;
        }
        ni = nj_object_array_new(vm, NJ_C_ITEM, cap);
        if (!ni) {
            return nj_throw_oom(vm);
        }
        for (i = 0; i < n && items && (nj_u4)i < items->length; i++) {
            nj_array_set_ref(ni, (nj_u4)i, nj_array_get_ref(items, (nj_u4)i));
        }
        rput(vm, form, NJ_C_FORM, "fmItems", D_ITEMARR, ni);
        items = ni;
    }
    for (i = n; i > at; i--) {
        nj_array_set_ref(items, (nj_u4)i, nj_array_get_ref(items, (nj_u4)(i - 1)));
    }
    nj_array_set_ref(items, (nj_u4)at, item);
    rput(vm, item, NJ_C_ITEM, "itOwner", D_FORM, form);
    rput(vm, item, NJ_C_ITEM, "itGraphics", D_GFX,
         rget(vm, form, NJ_C_FORM, "fmBuffer", D_IMAGE)
             ? rget(vm, form, NJ_C_FORM, "fmBuffer", D_IMAGE) : NULL);
    fput(vm, form, NJ_C_FORM, "fmCount", D_INT, n + 1);
    return NJ_OK;
}

NJFN(form_append_str)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_ref item;
    nj_status st;
    nj_value a[3];

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    item = nj_object_new(vm, NJ_C_STRINGITEM);
    if (!item) {
        return new_failed(vm);
    }
    a[0].r = NULL;      /* label */
    a[1].r = s;         /* text  */
    a[2].i = 0;         /* PLAIN */
    st = nj_call_special(vm, item, NJ_C_STRINGITEM, "<init>",
                         "(Ljava/lang/String;Ljava/lang/String;I)V", a, NULL);
    if (st != NJ_OK) {
        return st;
    }
    st = form_add_item(vm, self, item, fget(vm, self, NJ_C_FORM, "fmCount", D_INT));
    if (st != NJ_OK) {
        return st;
    }
    ret->i = fget(vm, self, NJ_C_FORM, "fmCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(form_append_img)
{
    nj_ref self = NJ_THIS(args);
    nj_ref img = NJ_ARG_REF(args, 0);
    nj_ref item;
    nj_status st;
    nj_value a[4];

    if (!img) {
        return nj_throw(vm, "java/lang/NullPointerException", "image is null");
    }
    item = nj_object_new(vm, NJ_C_IMAGEITEM);
    if (!item) {
        return new_failed(vm);
    }
    a[0].r = NULL;                      /* label  */
    a[1].r = img;                       /* image  */
    a[2].i = 0;                         /* layout */
    a[3].r = nj_string_new(vm, "");     /* alt    */
    st = nj_call_special(vm, item, NJ_C_IMAGEITEM, "<init>",
                         "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;)V",
                         a, NULL);
    if (st != NJ_OK) {
        return st;
    }
    st = form_add_item(vm, self, item, fget(vm, self, NJ_C_FORM, "fmCount", D_INT));
    if (st != NJ_OK) {
        return st;
    }
    ret->i = fget(vm, self, NJ_C_FORM, "fmCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(form_append_item)
{
    nj_ref self = NJ_THIS(args);
    nj_status st = form_add_item(vm, self, NJ_ARG_REF(args, 0),
                                 fget(vm, self, NJ_C_FORM, "fmCount", D_INT));
    if (st != NJ_OK) {
        return st;
    }
    ret->i = fget(vm, self, NJ_C_FORM, "fmCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(form_insert_str)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref s = NJ_ARG_REF(args, 1);
    nj_ref item;
    nj_status st;
    nj_value a[3];

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    item = nj_object_new(vm, NJ_C_STRINGITEM);
    if (!item) {
        return nj_throw_oom(vm);
    }
    a[0].r = NULL;
    a[1].r = s;
    a[2].i = 0;
    st = nj_call_special(vm, item, NJ_C_STRINGITEM, "<init>",
                         "(Ljava/lang/String;Ljava/lang/String;I)V", a, NULL);
    if (st != NJ_OK) {
        return st;
    }
    return form_add_item(vm, self, item, at);
}

NJFN(form_insert_img)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref img = NJ_ARG_REF(args, 1);
    nj_ref item;
    nj_status st;
    nj_value a[4];

    if (!img) {
        return nj_throw(vm, "java/lang/NullPointerException", "image is null");
    }
    item = nj_object_new(vm, NJ_C_IMAGEITEM);
    if (!item) {
        return new_failed(vm);
    }
    a[0].r = NULL;                      /* label  */
    a[1].r = img;                       /* image  */
    a[2].i = 0;                         /* layout */
    a[3].r = nj_string_new(vm, "");     /* alt    */
    st = nj_call_special(vm, item, NJ_C_IMAGEITEM, "<init>",
                         "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;)V",
                         a, NULL);
    if (st != NJ_OK) {
        return st;
    }
    return form_add_item(vm, self, item, at);
}

NJFN(form_insert_item)
{
    return form_add_item(vm, NJ_THIS(args), NJ_ARG_REF(args, 1),
                         NJ_ARG_INT(args, 0));
}

NJFN(form_delete)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_FORM, "fmCount", D_INT);
    nj_s4 i;

    if (at < 0 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    if (items) {
        for (i = at; i < n - 1; i++) {
            nj_array_set_ref(items, (nj_u4)i,
                             nj_array_get_ref(items, (nj_u4)(i + 1)));
        }
        nj_array_set_ref(items, (nj_u4)(n - 1), NULL);
    }
    fput(vm, self, NJ_C_FORM, "fmCount", D_INT, n - 1);
    if (fget(vm, self, NJ_C_FORM, "fmIndex", D_INT) >= n - 1) {
        fput(vm, self, NJ_C_FORM, "fmIndex", D_INT, n - 2);
    }
    return NJ_OK;
}

NJFN(form_deleteAll)
{
    nj_ref self = NJ_THIS(args);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_FORM, "fmCount", D_INT);
    nj_s4 i;

    if (items) {
        for (i = 0; i < n && (nj_u4)i < items->length; i++) {
            nj_array_set_ref(items, (nj_u4)i, NULL);
        }
    }
    fput(vm, self, NJ_C_FORM, "fmCount", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmIndex", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmScroll", D_INT, 0);
    return NJ_OK;
}

NJFN(form_size)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_FORM, "fmCount", D_INT);
    return NJ_OK;
}

NJFN(form_get)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_FORM, "fmCount", D_INT);

    if (at < 0 || at >= n || !items || (nj_u4)at >= items->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = nj_array_get_ref(items, (nj_u4)at);
    return NJ_OK;
}

NJFN(form_set)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref item = NJ_ARG_REF(args, 1);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_FORM, "fmCount", D_INT);

    if (!item) {
        return nj_throw(vm, "java/lang/NullPointerException", "item is null");
    }
    if (at < 0 || at >= n || !items || (nj_u4)at >= items->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    nj_array_set_ref(items, (nj_u4)at, item);
    rput(vm, item, NJ_C_ITEM, "itOwner", D_FORM, self);
    return NJ_OK;
}

NJFN(form_setItemStateListener)
{
    rput(vm, NJ_THIS(args), NJ_C_FORM, "fmItemListener", D_ISL,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* List                                                                */
/* ------------------------------------------------------------------ */
/*
 * A List keeps StringItem objects in the Item[] it inherits from Form, so the
 * inherited layout machinery works unchanged; the parallel String/Image arrays
 * are views rebuilt after every mutation.  list_wrap() builds one element.
 */
static void list_sync(nj_vm *vm, nj_ref self);

static nj_ref list_wrap(nj_vm *vm, nj_ref s, nj_ref img)
{
    nj_ref item = nj_object_new(vm, NJ_C_STRINGITEM);
    nj_value a[3];

    if (!item) {
        return NULL;   /* the pending exception names the class */
    }
    a[0].r = NULL;
    a[1].r = s;
    a[2].i = 0;
    if (nj_call_special(vm, item, NJ_C_STRINGITEM, "<init>",
                        "(Ljava/lang/String;Ljava/lang/String;I)V", a,
                        NULL) != NJ_OK) {
        return NULL;
    }
    if (img) {
        rput(vm, item, NJ_C_ITEM, "itImage", D_IMAGE, img);
    }
    return item;
}

NJFN(list_init)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 type = NJ_ARG_INT(args, 1);

    d_init_on(vm, self);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, NJ_ARG_REF(args, 0));
    rput(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR, NULL);
    fput(vm, self, NJ_C_FORM, "fmCount", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmIndex", D_INT, 0);
    fput(vm, self, NJ_C_FORM, "fmScroll", D_INT, 0);
    rput(vm, self, NJ_C_FORM, "fmItemListener", D_ISL, NULL);
    rput(vm, self, NJ_C_FORM, "fmBuffer", D_IMAGE, NULL);
    if (type < NJ_CHOICE_EXCLUSIVE || type > NJ_CHOICE_IMPLICIT) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "list type must be EXCLUSIVE, MULTIPLE or IMPLICIT");
    }
    fput(vm, self, NJ_C_LIST, "lsType", D_INT, type);
    rput(vm, self, NJ_C_LIST, "lsStrings", D_STRARR, NULL);
    rput(vm, self, NJ_C_LIST, "lsImages", D_IMGARR, NULL);
    fput(vm, self, NJ_C_LIST, "lsCount", D_INT, 0);
    fput(vm, self, NJ_C_LIST, "lsIndex", D_INT, 0);
    fput(vm, self, NJ_C_LIST, "lsFit", D_INT, 0);
    rput(vm, self, NJ_C_LIST, "lsFont", D_FONT, NULL);
    if (type == NJ_CHOICE_IMPLICIT) {
        rput(vm, self, NJ_C_LIST, "lsSelect", D_CMD,
             rgets(vm, NJ_C_LIST, "SELECT_COMMAND", D_CMD));
    }
    return NJ_OK;
}

NJFN(list_init_arrays)
{
    nj_ref self = NJ_THIS(args);
    nj_ref strs = NJ_ARG_REF(args, 2);
    nj_ref imgs = NJ_ARG_REF(args, 3);
    nj_u4 i;

    if (list_init(vm, th, args, ret) != NJ_OK) {
        return NJ_ERR;
    }
    /* imageElements may be null; only stringElements is required. */
    if (!strs) {
        return nj_throw(vm, "java/lang/NullPointerException",
                        "strings must not be null");
    }
    if (imgs && strs->length != imgs->length) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "strings and images differ in length");
    }
    for (i = 0u; i < strs->length; i++) {
        nj_ref s = nj_array_get_ref(strs, i);
        nj_ref it;
        if (!s) {
            return nj_throw(vm, "java/lang/NullPointerException",
                            "list element is null");
        }
        it = list_wrap(vm, s, imgs ? nj_array_get_ref(imgs, i) : NULL);
        if (!it) {
            return vm->exception ? NJ_ERR : nj_throw_oom(vm);
        }
        if (form_add_item(vm, self, it, (nj_s4)i) != NJ_OK) {
            return NJ_ERR;
        }
    }
    rput(vm, self, NJ_C_LIST, "lsStrings", D_STRARR, strs);
    rput(vm, self, NJ_C_LIST, "lsImages", D_IMGARR, imgs);
    fput(vm, self, NJ_C_LIST, "lsCount", D_INT, (nj_s4)strs->length);
    fput(vm, self, NJ_C_LIST, "lsIndex", D_INT, 0);
    return NJ_OK;
}

NJFN(list_getType)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_LIST, "lsType", D_INT);
    return NJ_OK;
}

/* Append or insert one element, keeping both representations in step. */
static nj_status list_add(nj_vm *vm, nj_ref self, nj_ref s, nj_ref img,
                          nj_s4 at)
{
    nj_ref item;

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    item = list_wrap(vm, s, img);
    if (!item) {
        return vm->exception ? NJ_ERR : nj_throw_oom(vm);
    }
    return form_add_item(vm, self, item, at);
}

/* List.append(String) returns the index of the new element (MIDP 2.0). */
NJFN(list_append_str)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_status st = list_add(vm, self, NJ_ARG_REF(args, 0), NULL, at);
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, self);
    ret->i = fget(vm, self, NJ_C_LIST, "lsCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(list_append_img)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_status st = list_add(vm, self, NJ_ARG_REF(args, 0), NJ_ARG_REF(args, 1),
                            at);
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, self);
    ret->i = fget(vm, self, NJ_C_LIST, "lsCount", D_INT) - 1;
    return NJ_OK;
}

NJFN(list_insert_str)
{
    nj_ref self = NJ_THIS(args);
    nj_status st = list_add(vm, self, NJ_ARG_REF(args, 1), NULL,
                            NJ_ARG_INT(args, 0));
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, self);
    return NJ_OK;
}

NJFN(list_insert_img)
{
    nj_ref self = NJ_THIS(args);
    nj_status st = list_add(vm, self, NJ_ARG_REF(args, 1), NJ_ARG_REF(args, 2),
                            NJ_ARG_INT(args, 0));
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, self);
    return NJ_OK;
}

/*
 * List keeps its Item[] (inherited from Form) as the source of truth; the
 * parallel String/Image arrays are views rebuilt after every mutation so the
 * native renderer can walk either representation.
 */
static void list_sync(nj_vm *vm, nj_ref self)
{
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_FORM, "fmCount", D_INT);
    nj_ref strs;
    nj_ref imgs;
    nj_s4 i;

    if (!items) {
        return;
    }
    strs = nj_object_array_new(vm, "java/lang/String", (nj_u4)n);
    imgs = nj_object_array_new(vm, NJ_C_IMAGE, (nj_u4)n);
    if (!strs || !imgs) {
        return;
    }
    for (i = 0; i < n && (nj_u4)i < items->length; i++) {
        nj_ref it = nj_array_get_ref(items, (nj_u4)i);
        nj_ref s = NULL;
        nj_ref im = NULL;
        if (it) {
            s = rget(vm, it, NJ_C_STRINGITEM, "siText", D_STR);
            im = rget(vm, it, NJ_C_ITEM, "itImage", D_IMAGE);
        }
        nj_array_set_ref(strs, (nj_u4)i, s);
        nj_array_set_ref(imgs, (nj_u4)i, im);
    }
    rput(vm, self, NJ_C_LIST, "lsStrings", D_STRARR, strs);
    rput(vm, self, NJ_C_LIST, "lsImages", D_IMGARR, imgs);
    fput(vm, self, NJ_C_LIST, "lsCount", D_INT, n);
}

NJFN(list_delete)
{
    nj_status st = form_delete(vm, th, args, ret);
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, NJ_THIS(args));
    return NJ_OK;
}

NJFN(list_deleteAll)
{
    nj_status st = form_deleteAll(vm, th, args, ret);
    if (st != NJ_OK) {
        return st;
    }
    list_sync(vm, NJ_THIS(args));
    fput(vm, NJ_THIS(args), NJ_C_LIST, "lsIndex", D_INT, 0);
    return NJ_OK;
}

NJFN(list_size)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_LIST, "lsCount", D_INT);
    return NJ_OK;
}

/*
 * List keeps its elements as StringItems in the Screen item array, and
 * list_sync() maintains lsStrings/lsImages as views of those.  These four
 * accessors therefore work on the List's own arrays: forwarding to the
 * ChoiceGroup ones would look up ChoiceGroup's fields on a List object, which
 * is a different class with a different layout.
 */
NJFN(list_getString)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref strs = rget(vm, self, NJ_C_LIST, "lsStrings", D_STRARR);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (at < 0 || at >= n || !strs || (nj_u4)at >= strs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = nj_array_get_ref(strs, (nj_u4)at);
    return NJ_OK;
}

NJFN(list_setString)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref str = NJ_ARG_REF(args, 1);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_ref it;

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (at < 0 || at >= n || !items || (nj_u4)at >= items->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    it = nj_array_get_ref(items, (nj_u4)at);
    if (it) {
        rput(vm, it, NJ_C_STRINGITEM, "siText", D_STR, str);
    }
    list_sync(vm, self);
    return NJ_OK;
}

NJFN(list_getImage)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref imgs = rget(vm, self, NJ_C_LIST, "lsImages", D_IMGARR);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (at < 0 || at >= n || !imgs || (nj_u4)at >= imgs->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = nj_array_get_ref(imgs, (nj_u4)at);
    return NJ_OK;
}

NJFN(list_setImage)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref img = NJ_ARG_REF(args, 1);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_ref it;

    if (at < 0 || at >= n || !items || (nj_u4)at >= items->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    it = nj_array_get_ref(items, (nj_u4)at);
    if (it) {
        rput(vm, it, NJ_C_ITEM, "itImage", D_IMAGE, img);
    }
    list_sync(vm, self);
    return NJ_OK;
}

NJFN(list_getSelectedIndex)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_LIST, "lsIndex", D_INT);
    return NJ_OK;
}

NJFN(list_setSelectedIndex)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (at < 0 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    fput(vm, self, NJ_C_LIST, "lsIndex", D_INT, at);
    return NJ_OK;
}

NJFN(list_isSelected)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (at < 0 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    /* List items carry no per-element flag of their own; the cursor is the
     * selection (MIDP keeps this consistent for all three list types). */
    ret->i = (at == fget(vm, self, NJ_C_LIST, "lsIndex", D_INT)) ? 1 : 0;
    return NJ_OK;
}

/* List.setSelectedFlags(boolean[]) is void in MIDP; a List has one cursor. */
NJFN(list_setSelectedFlags)
{
    nj_ref self = NJ_THIS(args);
    nj_ref flags = NJ_ARG_REF(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_s4 i;

    if (!flags) {
        return nj_throw(vm, "java/lang/NullPointerException", "flags is null");
    }
    for (i = 0; i < n && (nj_u4)i < flags->length; i++) {
        if (flags->u.bytes[i]) {
            fput(vm, self, NJ_C_LIST, "lsIndex", D_INT, i);
            return NJ_OK;
        }
    }
    return NJ_OK;
}

/* setSelectedIndex(int index, boolean selected): a List cursor cannot be
 * deselected, so `false` on the current row is a legal no-op. */
NJFN(list_setSelectedIndex2)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 on = NJ_ARG_INT(args, 1);

    if (!on) {
        return NJ_OK;
    }
    if (at < 0 || at >= fget(vm, self, NJ_C_LIST, "lsCount", D_INT)) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    fput(vm, self, NJ_C_LIST, "lsIndex", D_INT, at);
    return NJ_OK;
}

/* set(int index, String text, Image image) */
NJFN(list_set)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref str = NJ_ARG_REF(args, 1);
    nj_ref img = NJ_ARG_REF(args, 2);
    nj_ref items = rget(vm, self, NJ_C_FORM, "fmItems", D_ITEMARR);
    nj_ref it;

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if (at < 0 || at >= fget(vm, self, NJ_C_LIST, "lsCount", D_INT) ||
        !items || (nj_u4)at >= items->length) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    it = nj_array_get_ref(items, (nj_u4)at);
    if (it) {
        rput(vm, it, NJ_C_STRINGITEM, "siText", D_STR, str);
        rput(vm, it, NJ_C_ITEM, "itImage", D_IMAGE, img);
    }
    list_sync(vm, self);
    return NJ_OK;
}

/* setSelectCommand(Command): only an IMPLICIT List has a select action. */
NJFN(list_setSelectCommand)
{
    nj_ref self = NJ_THIS(args);
    nj_ref c = NJ_ARG_REF(args, 0);

    if (!c) {
        return nj_throw(vm, "java/lang/NullPointerException", "command is null");
    }
    if (fget(vm, self, NJ_C_LIST, "lsType", D_INT) != NJ_CHOICE_IMPLICIT) {
        return nj_throw(vm, "java/lang/IllegalStateException",
                        "only an IMPLICIT List has a select command");
    }
    /*
     * The type is NOT checked.  JSR 118 says the select command should be of
     * type ITEM, but a real phone accepted 贪吃蛇经典版_4515's Command of type
     * OK here, and refusing it killed the MIDlet in its constructor - three
     * frames and a dead run, which is a certain failure, against a soft key
     * that shows a slightly odd label, which is cosmetic.  When those are the
     * two outcomes, take the cosmetic one.
     */
    rput(vm, self, NJ_C_LIST, "lsSelect", D_CMD, c);
    return NJ_OK;
}

NJFN(list_getSelectedFlags)
{
    nj_ref self = NJ_THIS(args);
    nj_ref flags = NJ_ARG_REF(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);
    nj_s4 i, count = 0;

    if (!flags) {
        return nj_throw(vm, "java/lang/NullPointerException", "flags is null");
    }
    for (i = 0; i < n && (nj_u4)i < flags->length; i++) {
        int on = (i == fget(vm, self, NJ_C_LIST, "lsIndex", D_INT)) ? 1 : 0;
        flags->u.bytes[i] = (nj_u1)on;
        count += on;
    }
    ret->i = count;
    return NJ_OK;
}

NJFN(list_setFitPolicy)
{
    fput(vm, NJ_THIS(args), NJ_C_LIST, "lsFit", D_INT,
         NJ_ARG_INT(args, 0) ? 1 : 0);
    return NJ_OK;
}

NJFN(list_getFitPolicy)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_LIST, "lsFit", D_INT);
    return NJ_OK;
}

NJFN(list_setFont)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_ref f = NJ_ARG_REF(args, 1);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (!f) {
        return nj_throw(vm, "java/lang/NullPointerException", "font is null");
    }
    if (at < -1 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    rput(vm, self, NJ_C_LIST, "lsFont", D_FONT, f);
    return NJ_OK;
}

NJFN(list_getFont)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 at = NJ_ARG_INT(args, 0);
    nj_s4 n = fget(vm, self, NJ_C_LIST, "lsCount", D_INT);

    if (at < -1 || at >= n) {
        return nj_throw(vm, "java/lang/IndexOutOfBoundsException", NULL);
    }
    ret->r = rget(vm, self, NJ_C_LIST, "lsFont", D_FONT);
    return NJ_OK;
}

NJFN(list_getSelectCommand)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_LIST, "lsSelect", D_CMD);
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* TextBox                                                             */
/* ------------------------------------------------------------------ */
NJFN(tb_init)
{
    nj_ref self = NJ_THIS(args);
    nj_ref title = NJ_ARG_REF(args, 0);
    nj_ref text = NJ_ARG_REF(args, 1);
    nj_s4 max = NJ_ARG_INT(args, 2);
    nj_s4 constraints = NJ_ARG_INT(args, 3);
    nj_ref chars;

    (void)d_init(vm, th, args, ret);
    text = text_or_empty(vm, text);
    if (!text) {
        return nj_throw_oom(vm);
    }
    if (max <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "maxSize must be positive");
    }
    if ((constraints & 0xFFFF) > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown constraints");
    }
    if (nj_string_len(text) > (nj_u4)max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "initial text longer than maxSize");
    }
    if (!tf_allowed(constraints, nj_string_chars(text),
                    (int)nj_string_len(text))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "initial text violates the constraints");
    }
    chars = nj_char_array_new(vm, (nj_u4)max);
    if (!chars) {
        return nj_throw_oom(vm);
    }
    if (nj_string_len(text) > 0u) {
        memcpy(chars->u.bytes, nj_string_chars(text),
               (nj_size)nj_string_len(text) * sizeof(nj_u2));
    }
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, title);
    rput(vm, self, NJ_C_TEXTBOX, "tbText", D_STR, text);
    rput(vm, self, NJ_C_TEXTBOX, "tbChars", D_CHARR, chars);
    fput(vm, self, NJ_C_TEXTBOX, "tbMax", D_INT, max);
    fput(vm, self, NJ_C_TEXTBOX, "tbConstraints", D_INT, constraints);
    fput(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT, (nj_s4)nj_string_len(text));
    fput(vm, self, NJ_C_TEXTBOX, "tbSelChar", D_INT, 0);
    fput(vm, self, NJ_C_TEXTBOX, "tbInputMode", D_INT, -1);
    rput(vm, self, NJ_C_TEXTBOX, "tbInputModeName", D_STR, NULL);
    rput(vm, self, NJ_C_TEXTBOX, "tbBuffer", D_IMAGE, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

static nj_status tb_sync(nj_vm *vm, nj_ref self, const nj_u2 *s, int n)
{
    nj_ref chars = rget(vm, self, NJ_C_TEXTBOX, "tbChars", D_CHARR);
    nj_ref str;

    if (!chars || (nj_u4)n > chars->length) {
        return NJ_OK;
    }
    if (n > 0) {
        memcpy(chars->u.bytes, s, (nj_size)n * sizeof(nj_u2));
    }
    if ((nj_u4)n < chars->length) {
        memset((nj_u2 *)chars->u.bytes + n, 0,
               (nj_size)(chars->length - (nj_u4)n) * sizeof(nj_u2));
    }
    str = nj_new_string_utf16(vm, s, n);
    if (!str) {
        return nj_throw_oom(vm);
    }
    rput(vm, self, NJ_C_TEXTBOX, "tbText", D_STR, str);
    return NJ_OK;
}

/* Resolve focus on every event: a native editor never retains a Java object. */
static nj_ref text_focus(nj_vm *vm, int *box)
{
    nj_ref d = nj_midp_current(vm);
    *box = 0;
    if (isa(vm, d, NJ_C_TEXTBOX)) { *box = 1; return d; }
    if (isa(vm, d, NJ_C_FORM)) {
        nj_ref items = rget(vm, d, NJ_C_FORM, "fmItems", D_ITEMARR);
        nj_s4 at = fget(vm, d, NJ_C_FORM, "fmIndex", D_INT);
        if (items && at >= 0 && (nj_u4)at < items->length) {
            nj_ref it = nj_array_get_ref(items, (nj_u4)at);
            if (isa(vm, it, NJ_C_TEXTFIELD)) { return it; }
        }
    }
    return NULL;
}

void nj_midp_text_input_sync(nj_vm *vm)
{
    int box;
    nj_ref it, disp, str;
    const char *cls;
    nj_text_input_state state;
    if (!vm || !vm->port || !vm->port->text_input) { return; }
    memset(&state, 0, sizeof(state));
    disp = nj_midp_display(vm);
    if (!disp) { return; }
    it = text_focus(vm, &box);
    cls = box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD;
    if (it) {
        state.constraints = (nj_u4)fget(vm, it, cls,
                                 box ? "tbConstraints" : "tfConstraints", D_INT);
        state.max_length = fget(vm, it, cls, box ? "tbMax" : "tfMax", D_INT);
        if (state.constraints & 0x20000u) { it = NULL; }
    }
    state.session = (nj_u4)fget(vm, disp, NJ_C_DISPLAY, "dpImeSession", D_INT);
    if (it != rget(vm, disp, NJ_C_DISPLAY, "dpImeFocus", D_ITEM) ||
        state.constraints != (nj_u4)fget(vm, disp, NJ_C_DISPLAY, "dpImeConstraints", D_INT) ||
        state.max_length != fget(vm, disp, NJ_C_DISPLAY, "dpImeMax", D_INT)) {
        if (++state.session == 0u) { ++state.session; }
        rput(vm, disp, NJ_C_DISPLAY, "dpImeFocus", D_ITEM, it);
        fput(vm, disp, NJ_C_DISPLAY, "dpImeSession", D_INT, (nj_s4)state.session);
        fput(vm, disp, NJ_C_DISPLAY, "dpImeSequence", D_INT, 0);
        fput(vm, disp, NJ_C_DISPLAY, "dpImeConstraints", D_INT, (nj_s4)state.constraints);
        fput(vm, disp, NJ_C_DISPLAY, "dpImeMax", D_INT, state.max_length);
    }
    state.active = it != NULL;
    state.multiline = box;
    state.sequence = (nj_u4)fget(vm, disp, NJ_C_DISPLAY, "dpImeSequence", D_INT);
    str = it ? rget(vm, it, cls, box ? "tbText" : "tfText", D_STR) : NULL;
    state.length = str ? (int)nj_string_len(str) : 0;
    state.text = str ? nj_string_chars(str) : NULL;
    state.cursor = it ? fget(vm, it, cls, box ? "tbCursor" : "tfCursor", D_INT) : 0;
    vm->port->text_input(vm->port->ud, &state);
}

static int text_high(nj_u2 c) { return c >= 0xD800u && c <= 0xDBFFu; }
static int text_low(nj_u2 c) { return c >= 0xDC00u && c <= 0xDFFFu; }

/* Strict standard UTF-8, unlike the modified UTF-8 used by Java class files.
 * Reject the entire commit if malformed; never expose a partial composition. */
static int text_decode(const char *s, nj_u2 *out)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0, bytes = 0;
    if (!s) { return -1; }
    while (*p) {
        nj_u4 cp, min;
        int more, k;
        unsigned char c = *p++;
        if (++bytes >= NJ_TEXT_INPUT_BYTES) { return -1; }
        if (c < 0x80u) { cp = c; min = 0; more = 0; }
        else if (c >= 0xC2u && c <= 0xDFu) { cp = c & 31u; min = 0x80u; more = 1; }
        else if (c >= 0xE0u && c <= 0xEFu) { cp = c & 15u; min = 0x800u; more = 2; }
        else if (c >= 0xF0u && c <= 0xF4u) { cp = c & 7u; min = 0x10000u; more = 3; }
        else { return -1; }
        for (k = 0; k < more; k++) {
            if ((*p & 0xC0u) != 0x80u || ++bytes >= NJ_TEXT_INPUT_BYTES) { return -1; }
            cp = (cp << 6) | (*p++ & 63u);
        }
        if (cp < min || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) { return -1; }
        if (cp < 32u && cp != '\n') { return -1; }
        if (cp <= 0xFFFFu) { out[n++] = (nj_u2)cp; }
        else {
            cp -= 0x10000u;
            out[n++] = (nj_u2)(0xD800u | (cp >> 10));
            out[n++] = (nj_u2)(0xDC00u | (cp & 1023u));
        }
    }
    return n;
}

/*
 * Key-editor commands, private to this file (the port's nj_text_edit codes
 * stay 1-6).  They mirror what the reference runtime's TextBox/TextField
 * editor does when FIRE/'*' is pressed: the character under the caret is
 * replaced or removed, and a character at the end of the text is appended.
 */
#define TEXT_EDIT_REPLACE_ONE 101  /* replace the caret character, else append */
#define TEXT_EDIT_DELETE_AT   102  /* remove the caret character */

static int text_change(nj_vm *vm, const nj_u2 *insert, int count, int edit)
{
    int box, len, at, begin, end, newlen;
    nj_ref it, str;
    const char *cls, *cursor;
    nj_s4 constraints, max;
    const nj_u2 *old;
    nj_u2 *buf;
    nj_status st;
    nj_u4 mark;
    if (!vm) { return 0; }
    it = text_focus(vm, &box);
    if (!it) { return 0; }
    cls = box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD;
    cursor = box ? "tbCursor" : "tfCursor";
    constraints = fget(vm, it, cls, box ? "tbConstraints" : "tfConstraints", D_INT);
    if (constraints & 0x20000) { return 0; }
    str = rget(vm, it, cls, box ? "tbText" : "tfText", D_STR);
    len = str ? (int)nj_string_len(str) : 0;
    old = str ? nj_string_chars(str) : NULL;
    at = fget(vm, it, cls, cursor, D_INT);
    if (at < 0) { at = 0; }
    if (at > len) { at = len; }
    if (at > 0 && at < len && text_high(old[at-1]) && text_low(old[at])) { at--; }
    begin = end = at;
    switch (edit) {
    case NJ_TEXT_LEFT:
    case NJ_TEXT_BACKSPACE:
        if (begin > 0) {
            begin--;
            if (begin > 0 && text_low(old[begin]) && text_high(old[begin-1])) { begin--; }
        }
        at = begin;
        break;
    case NJ_TEXT_RIGHT:
    case NJ_TEXT_DELETE:
        if (end < len) {
            end++;
            if (end < len && text_high(old[end-1]) && text_low(old[end])) { end++; }
        }
        if (edit == NJ_TEXT_RIGHT) { at = end; }
        break;
    case NJ_TEXT_HOME: at = 0; break;
    case NJ_TEXT_END: at = len; break;
    case TEXT_EDIT_REPLACE_ONE:   /* FIRE / NUM5 / '#' */
    case TEXT_EDIT_DELETE_AT:     /* '*' */
        begin = end = at;
        if (end < len) { end++; }
        break;
    case -1: begin = 0; end = len; break; /* complete native editor replacement */
    case 0: break;
    default: return 0;
    }
    if (edit > 0 && edit != NJ_TEXT_BACKSPACE && edit != NJ_TEXT_DELETE
        && edit != TEXT_EDIT_REPLACE_ONE && edit != TEXT_EDIT_DELETE_AT) {
        fput(vm, it, cls, cursor, D_INT, at);
        nj_midp_repaint(vm);
        return 1;
    }
    max = fget(vm, it, cls, box ? "tbMax" : "tfMax", D_INT);
    if (count > max - (len - (end - begin))) { return 0; }
    newlen = len - (end - begin) + count;
    if (newlen == len && !count && begin == end) { return 1; }
    buf = (nj_u2 *)nj_host_alloc(vm, (nj_size)(newlen + 1) * sizeof(nj_u2));
    if (!buf) { (void)nj_throw_oom(vm); return 0; }
    if (begin) { memcpy(buf, old, (nj_size)begin * sizeof(nj_u2)); }
    if (count) { memcpy(buf + begin, insert, (nj_size)count * sizeof(nj_u2)); }
    if (len > end) { memcpy(buf + begin + count, old + end, (nj_size)(len-end) * sizeof(nj_u2)); }
    if (!tf_allowed(constraints, buf, newlen)) { nj_host_free(vm, buf); return 0; }
    if ((constraints & 0xFFFF) == 5) {
        int i, dots = 0;
        for (i = 0; i < newlen; i++) {
            if ((buf[i] == '-' && i != 0) || (buf[i] == '.' && ++dots > 1)) {
                nj_host_free(vm, buf); return 0;
            }
        }
    }
    mark = nj_root_mark(vm);
    nj_root(vm, it);
    st = box ? tb_sync(vm, it, buf, newlen) : tf_sync(vm, it, buf, newlen);
    nj_host_free(vm, buf);
    if (st == NJ_OK) {
        if (edit == TEXT_EDIT_DELETE_AT) {
            fput(vm, it, cls, cursor, D_INT, at > 0 ? at - 1 : 0);
        } else {
            fput(vm, it, cls, cursor, D_INT, begin + count);
        }
        if (!box) { item_state_changed(vm, it); }
        nj_midp_repaint(vm);
    }
    nj_root_release(vm, mark);
    return st == NJ_OK;
}

/*
 * The reference runtime's key-driven editor (FreeJ2ME-Plus TextBox.java
 * screenKeyPressed / TextField.java keyPressed) is the behaviour the corpus
 * was written against: UP/DOWN cycle one 8-bit character set, FIRE or NUM5
 * replaces the character under the caret (appending at the end), '*' removes
 * the character under the caret, '#' inserts a space, and LEFT/RIGHT move the
 * caret.  The selection starts at index 0, so three FIRE taps type "aaa" -
 * exactly what 三国杀2．2美化版_1347's "创建用户" TextBox needs before 确定.
 *
 * Only the default input-mode table is used: no key moves charSetIdx in the
 * reference; only setInputMode() does.
 */
static const char text_charset_default[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    "!@#$%~^<.,;?/[]{}>&*()-_+'\"|`\n";

static int text_charset_len(void)
{
    return (int)(sizeof(text_charset_default) - 1u);
}

static int text_sel_char_get(nj_vm *vm, nj_ref it, int box)
{
    const char *cls = box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD;
    const char *fld = box ? "tbSelChar" : "tfSelChar";
    int n = text_charset_len();
    nj_s4 v = fget(vm, it, cls, fld, D_INT);
    if (v < 0 || v >= n) {
        v = 0;
    }
    return (int)v;
}

static void text_sel_char_put(nj_vm *vm, nj_ref it, int box, int v)
{
    fput(vm, it, box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD,
         box ? "tbSelChar" : "tfSelChar", D_INT, v);
}

/* After a caret move the reference points the selection at the character the
 * caret now sits on, when that character is in the set. */
static void text_sel_char_sync(nj_vm *vm, nj_ref it, int box,
                               const nj_u2 *s, int len, int at)
{
    int i, n = text_charset_len();
    if (!s || at < 0 || at >= len) {
        return;
    }
    for (i = 0; i < n; i++) {
        if ((nj_u2)(unsigned char)text_charset_default[i] == s[at]) {
            text_sel_char_put(vm, it, box, i);
            return;
        }
    }
}

/*
 * Try a key against the focused text editor.  Returns 1 when the editor owned
 * it; 0 lets the key reach the command/soft-key handling exactly as before.
 */
static int text_editor_key(nj_vm *vm, nj_ref d, int action)
{
    int box = 0, at, len, sel, moved = 0;
    nj_ref it, str;
    const char *cls, *cursor;
    const nj_u2 *s;
    nj_s4 constraints;
    nj_u2 ch;

    if (!vm || !d) {
        return 0;
    }
    if (!isa(vm, d, NJ_C_TEXTBOX) && !isa(vm, d, NJ_C_FORM)) {
        return 0;
    }
    it = text_focus(vm, &box);
    if (!it) {
        return 0;
    }
    cls = box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD;
    constraints = fget(vm, it, cls,
                       box ? "tbConstraints" : "tfConstraints", D_INT);
    if ((constraints & 0x20000) != 0) {
        return 0;   /* UNEDITABLE: the keys belong to the Commands */
    }
    cursor = box ? "tbCursor" : "tfCursor";
    str = rget(vm, it, cls, box ? "tbText" : "tfText", D_STR);
    len = str ? (int)nj_string_len(str) : 0;
    s = str ? nj_string_chars(str) : NULL;
    at = fget(vm, it, cls, cursor, D_INT);
    if (at < 0) { at = 0; }
    if (at > len) { at = len; }
    sel = text_sel_char_get(vm, it, box);

    switch (action) {
    case NJ_MIDP_KEY_UP:
        sel = (sel + 1) % text_charset_len();
        break;
    case NJ_MIDP_KEY_DOWN:
        sel = (sel - 1 + text_charset_len()) % text_charset_len();
        break;
    case NJ_MIDP_KEY_LEFT:
        if (at <= 0) {
            return 0;   /* reference: no movement, key falls through */
        }
        at--;
        if (at > 0 && text_low(s[at]) && text_high(s[at - 1])) {
            at--;
        }
        fput(vm, it, cls, cursor, D_INT, at);
        text_sel_char_sync(vm, it, box, s, len, at);
        moved = 1;
        break;
    case NJ_MIDP_KEY_RIGHT:
        if (at < len) {
            at++;
            if (at < len && text_high(s[at - 1]) && text_low(s[at])) {
                at++;
            }
            fput(vm, it, cls, cursor, D_INT, at);
            text_sel_char_sync(vm, it, box, s, len, at);
            moved = 1;
        } else if (!box) {
            /* TextField's keyPressed also inserts on RIGHT at the end. */
            ch = (nj_u2)(unsigned char)text_charset_default[sel];
            (void)text_change(vm, &ch, 1, TEXT_EDIT_REPLACE_ONE);
        } else {
            return 0;   /* TextBox: no movement, key falls through */
        }
        break;
    case NJ_MIDP_KEY_FIRE:
    case NJ_MIDP_KEY_NUM5:
        ch = (nj_u2)(unsigned char)text_charset_default[sel];
        (void)text_change(vm, &ch, 1, TEXT_EDIT_REPLACE_ONE);
        break;
    case NJ_MIDP_KEY_STAR:
        (void)text_change(vm, NULL, 0, TEXT_EDIT_DELETE_AT);
        break;
    case NJ_MIDP_KEY_POUND:
        /* Reference: the space is refused only for the exact union constraint
         * NUMERIC|EMAILADDR|PHONENUMBER|DECIMAL (7); every other text
         * constraint accepts one. */
        if (constraints == 7) {
            return 0;
        }
        ch = ' ';
        (void)text_change(vm, &ch, 1, 0);
        break;
    default:
        return 0;
    }
    text_sel_char_put(vm, it, box, sel);
    if (moved && !box) {
        item_state_changed(vm, it);
    }
    nj_midp_repaint(vm);
    return 1;
}

int nj_midp_text(nj_vm *vm, const char *utf8)
{
    nj_u2 chars[NJ_TEXT_INPUT_BYTES];
    int n = text_decode(utf8, chars);
    return n > 0 ? text_change(vm, chars, n, 0) : 0;
}

int nj_midp_text_edit(nj_vm *vm, int edit)
{
    return edit > 0 ? text_change(vm, NULL, 0, edit) : 0;
}

int nj_midp_text_event(nj_vm *vm, const nj_event *event)
{
    nj_ref disp, it;
    int box, i, ok;
    nj_u4 session, sequence;
    if (!vm || !event) { return 0; }
    disp = nj_midp_display(vm);
    it = text_focus(vm, &box);
    if (!disp || !it || it != rget(vm, disp, NJ_C_DISPLAY, "dpImeFocus", D_ITEM)) { return 0; }
    session = (nj_u4)fget(vm, disp, NJ_C_DISPLAY, "dpImeSession", D_INT);
    if (!event->text_session || event->text_session != session) { return 0; }
    if (event->type == NJ_EV_TEXT_INPUT) { return nj_midp_text(vm, event->text); }
    if (event->type == NJ_EV_TEXT_EDIT) { return nj_midp_text_edit(vm, event->key); }
    if (event->type != NJ_EV_TEXT_REPLACE) { return 0; }
    sequence = (nj_u4)fget(vm, disp, NJ_C_DISPLAY, "dpImeSequence", D_INT);
    if (!event->text_sequence || event->text_sequence <= sequence) { return 0; }
    /* Acknowledge rejected input as well, so Android restores the valid value. */
    fput(vm, disp, NJ_C_DISPLAY, "dpImeSequence", D_INT, (nj_s4)event->text_sequence);
    if (event->text_length < 0 || (event->text_length && !event->text_utf16) ||
        event->text_cursor < 0 || event->text_cursor > event->text_length) { return 0; }
    for (i = 0; i < event->text_length; i++) {
        nj_u2 c = event->text_utf16[i];
        if ((c < 32u && c != '\n') || text_low(c)) { return 0; }
        if (text_high(c) && (++i >= event->text_length || !text_low(event->text_utf16[i]))) { return 0; }
    }
    i = event->text_cursor;
    if (i > 0 && i < event->text_length && text_high(event->text_utf16[i-1]) &&
        text_low(event->text_utf16[i])) { return 0; }
    ok = text_change(vm, event->text_utf16, event->text_length, -1);
    /* ItemStateListener may have moved focus: never update the new widget. */
    if (ok && it == text_focus(vm, &box)) {
        fput(vm, it, box ? NJ_C_TEXTBOX : NJ_C_TEXTFIELD,
             box ? "tbCursor" : "tfCursor", D_INT, event->text_cursor);
    }
    return ok;
}

NJFN(tb_getString)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_TEXTBOX, "tbText", D_STR);
    return NJ_OK;
}

NJFN(tb_setString)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    nj_s4 max = fget(vm, self, NJ_C_TEXTBOX, "tbMax", D_INT);

    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    if ((nj_s4)nj_string_len(s) > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTBOX, "tbConstraints", D_INT),
                    nj_string_chars(s), (int)nj_string_len(s))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    if (tb_sync(vm, self, nj_string_chars(s), (int)nj_string_len(s)) != NJ_OK) {
        return NJ_ERR;
    }
    fput(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT, (nj_s4)nj_string_len(s));
    return NJ_OK;
}

/* getChars(char[]) returns the number of characters copied (MIDP). */
NJFN(tb_getChars)
{
    nj_ref self = NJ_THIS(args);
    nj_ref dst = NJ_ARG_REF(args, 0);
    nj_ref src = rget(vm, self, NJ_C_TEXTBOX, "tbChars", D_CHARR);
    nj_ref text = rget(vm, self, NJ_C_TEXTBOX, "tbText", D_STR);
    nj_u4 n = 0u;

    if (!dst) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (src && text) {
        n = nj_string_len(text);
        if (n > dst->length) {
            n = dst->length;
        }
        if (n > 0u) {
            memcpy(dst->u.bytes, src->u.bytes, (nj_size)n * sizeof(nj_u2));
        }
    }
    ret->i = (nj_s4)n;
    return NJ_OK;
}

NJFN(tb_setChars)
{
    nj_ref self = NJ_THIS(args);
    nj_ref src = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 max = fget(vm, self, NJ_C_TEXTBOX, "tbMax", D_INT);

    if (!src) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > src->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (len > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTBOX, "tbConstraints", D_INT),
                    (const nj_u2 *)src->u.bytes + off, (int)len)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    if (tb_sync(vm, self, (const nj_u2 *)src->u.bytes + off, (int)len) != NJ_OK) {
        return NJ_ERR;
    }
    fput(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT, len);
    return NJ_OK;
}

NJFN(tb_size)
{
    nj_ref s = rget(vm, NJ_THIS(args), NJ_C_TEXTBOX, "tbText", D_STR);
    ret->i = s ? (nj_s4)nj_string_len(s) : 0;
    return NJ_OK;
}

NJFN(tb_getMaxSize)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTBOX, "tbMax", D_INT);
    return NJ_OK;
}

NJFN(tb_setMaxSize)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 max = NJ_ARG_INT(args, 0);
    nj_ref text = rget(vm, self, NJ_C_TEXTBOX, "tbText", D_STR);
    nj_ref chars;

    if (max <= 0) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "maxSize must be positive");
    }
    if (text && (nj_s4)nj_string_len(text) > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than the new maxSize");
    }
    chars = nj_char_array_new(vm, (nj_u4)max);
    if (!chars) {
        return nj_throw_oom(vm);
    }
    if (text && nj_string_len(text) > 0u) {
        memcpy(chars->u.bytes, nj_string_chars(text),
               (nj_size)nj_string_len(text) * sizeof(nj_u2));
    }
    rput(vm, self, NJ_C_TEXTBOX, "tbChars", D_CHARR, chars);
    fput(vm, self, NJ_C_TEXTBOX, "tbMax", D_INT, max);
    ret->i = max;
    return NJ_OK;
}

NJFN(tb_getConstraints)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTBOX, "tbConstraints", D_INT);
    return NJ_OK;
}

NJFN(tb_setConstraints)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 c = NJ_ARG_INT(args, 0);
    nj_ref text = rget(vm, self, NJ_C_TEXTBOX, "tbText", D_STR);

    if ((c & 0xFFFF) > 5) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "unknown constraints");
    }
    if (text && !tf_allowed(c, nj_string_chars(text),
                            (int)nj_string_len(text))) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "current text violates the new constraints");
    }
    fput(vm, self, NJ_C_TEXTBOX, "tbConstraints", D_INT, c);
    return NJ_OK;
}

NJFN(tb_setInitialInputMode)
{
    nj_ref self = NJ_THIS(args);
    nj_ref s = NJ_ARG_REF(args, 0);
    if (!s) {
        return nj_throw(vm, "java/lang/NullPointerException",
                        "input mode is null");
    }
    rput(vm, self, NJ_C_TEXTBOX, "tbInputModeName", D_STR, s);
    return NJ_OK;
}

static nj_status tb_insert_on(nj_vm *vm, nj_ref self, nj_value *args)
{
    nj_ref src = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1);
    nj_s4 len = NJ_ARG_INT(args, 2);
    nj_s4 at = NJ_ARG_INT(args, 3);
    nj_ref text = rget(vm, self, NJ_C_TEXTBOX, "tbText", D_STR);
    const nj_u2 *srcp = (const nj_u2 *)src->u.bytes;
    nj_s4 cur = text ? (nj_s4)nj_string_len(text) : 0;
    nj_s4 max = fget(vm, self, NJ_C_TEXTBOX, "tbMax", D_INT);
    nj_u2 *buf;

    if (!src) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL);
    }
    if (off < 0 || len < 0 || (nj_u4)(off + len) > src->length) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", NULL);
    }
    if (at < 0 || at > cur) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    if (cur + len > max) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text longer than maxSize");
    }
    if (!tf_allowed(fget(vm, self, NJ_C_TEXTBOX, "tbConstraints", D_INT),
                    (const nj_u2 *)src->u.bytes + off, (int)len)) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "text violates the constraints");
    }
    buf = (nj_u2 *)nj_host_alloc(vm, ((nj_size)cur + (nj_size)len + 1u) *
                                     sizeof(nj_u2));
    if (!buf) {
        return nj_throw_oom(vm);
    }
    if (at > 0) {
        memcpy(buf, nj_string_chars(text), (nj_size)at * sizeof(nj_u2));
    }
    memcpy(buf + at, srcp + off, (nj_size)len * sizeof(nj_u2));
    if (cur > at) {
        memcpy(buf + at + len, nj_string_chars(text) + at,
               (nj_size)(cur - at) * sizeof(nj_u2));
    }
    {
        nj_status st = tb_sync(vm, self, buf, (int)(cur + len));
        nj_host_free(vm, buf);
        if (st != NJ_OK) {
            return st;
        }
    }
    fput(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT, at + len);
    return NJ_OK;
}

NJFN(tb_insert)
{
    return tb_insert_on(vm, NJ_THIS(args), args);
}

/* insert(String src, int position) - the MIDP 2.0 String overload. */
NJFN(tb_insert_str)
{
    nj_ref str = NJ_ARG_REF(args, 0);
    nj_s4 at = NJ_ARG_INT(args, 1);
    nj_value a[4];

    if (!str) {
        return nj_throw(vm, "java/lang/NullPointerException", "text is null");
    }
    a[0].r = str;
    a[1].i = 0;
    a[2].i = (nj_s4)nj_string_len(str);
    a[3].i = at;
    return tb_insert_on(vm, NJ_THIS(args), a);
}

NJFN(tb_delete)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 off = NJ_ARG_INT(args, 0);
    nj_s4 len = NJ_ARG_INT(args, 1);
    nj_ref text = rget(vm, self, NJ_C_TEXTBOX, "tbText", D_STR);
    nj_s4 cur = text ? (nj_s4)nj_string_len(text) : 0;
    nj_u2 *buf;

    if (off < 0 || len < 0 || off + len > cur) {
        return nj_throw(vm, "java/lang/StringIndexOutOfBoundsException", NULL);
    }
    if (len == 0) {
        return NJ_OK;
    }
    buf = (nj_u2 *)nj_host_alloc(vm, ((nj_size)cur + 1u) * sizeof(nj_u2));
    if (!buf) {
        return nj_throw_oom(vm);
    }
    if (off > 0) {
        memcpy(buf, nj_string_chars(text), (nj_size)off * sizeof(nj_u2));
    }
    if (cur > off + len) {
        memcpy(buf + off, nj_string_chars(text) + off + len,
               (nj_size)(cur - off - len) * sizeof(nj_u2));
    }
    {
        nj_status st = tb_sync(vm, self, buf, (int)(cur - len));
        nj_host_free(vm, buf);
        if (st != NJ_OK) {
            return st;
        }
    }
    if (fget(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT) > off) {
        fput(vm, self, NJ_C_TEXTBOX, "tbCursor", D_INT, off);
    }
    return NJ_OK;
}

NJFN(tb_setTicker)
{
    return d_setTicker(vm, th, args, ret);
}

NJFN(tb_getTicker)
{
    return d_getTicker(vm, th, args, ret);
}

/* TextBox.getCaretPosition(): the insertion point the text machinery keeps in
 * tbCursor, or 0 when the field was never written. */
NJFN(tb_getCaretPosition)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_TEXTBOX, "tbCursor", D_INT);
    return NJ_OK;
}

/* ------------------------------------------------------------------ */
/* Alert and AlertType                                                 */
/* ------------------------------------------------------------------ */
static nj_status alert_init_on(nj_vm *vm, nj_ref self, nj_value *args)
{
    nj_ref title = NJ_ARG_REF(args, 0);
    nj_ref text = NJ_ARG_REF(args, 1);
    nj_ref img = NJ_ARG_REF(args, 2);
    nj_ref type = NJ_ARG_REF(args, 3);

    d_init_on(vm, self);
    rput(vm, self, NJ_C_DISPLAYABLE, F_D_TITLE, D_STR, title);
    rput(vm, self, NJ_C_ALERT, F_AL_STRING, D_STR, text);
    rput(vm, self, NJ_C_ALERT, F_AL_IMAGE, D_IMAGE, img);
    rput(vm, self, NJ_C_ALERT, F_AL_TYPE,
         "Ljavax/microedition/lcdui/AlertType;", type);
    fput(vm, self, NJ_C_ALERT, F_AL_TIMEOUT, D_INT, -2);
    fput(vm, self, NJ_C_ALERT, F_AL_INDEF, D_BOOL, 1);
    fput(vm, self, NJ_C_ALERT, AL_F_DEADLINE, D_INT, 0);
    rput(vm, self, NJ_C_ALERT, "alBuffer", D_IMAGE, NULL);
    return vm->exception ? NJ_ERR : NJ_OK;
}

NJFN(alert_init1)
{
    nj_value a[4];
    a[0].r = NJ_ARG_REF(args, 0);
    a[1].r = NULL;
    a[2].r = NULL;
    a[3].r = NULL;
    return alert_init_on(vm, NJ_THIS(args), a);
}

NJFN(alert_init4)
{
    return alert_init_on(vm, NJ_THIS(args), args);
}

NJFN(alert_getType)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_TYPE,
                  "Ljavax/microedition/lcdui/AlertType;");
    return NJ_OK;
}

NJFN(alert_setType)
{
    nj_ref self = NJ_THIS(args);
    nj_ref t = NJ_ARG_REF(args, 0);

    if (!t) {
        return nj_throw(vm, "java/lang/NullPointerException", "type is null");
    }
    rput(vm, self, NJ_C_ALERT, F_AL_TYPE,
         "Ljavax/microedition/lcdui/AlertType;", t);
    return NJ_OK;
}

NJFN(alert_getString)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_STRING, D_STR);
    return NJ_OK;
}

NJFN(alert_setString)
{
    rput(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_STRING, D_STR,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(alert_getImage)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_IMAGE, D_IMAGE);
    return NJ_OK;
}

NJFN(alert_setImage)
{
    rput(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_IMAGE, D_IMAGE,
         NJ_ARG_REF(args, 0));
    return NJ_OK;
}

NJFN(alert_getTimeout)
{
    ret->i = fget(vm, NJ_THIS(args), NJ_C_ALERT, F_AL_TIMEOUT, D_INT);
    return NJ_OK;
}

NJFN(alert_setTimeout)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 t = NJ_ARG_INT(args, 0);

    /* Alert.FOREVER (-2) is the only non-positive timeout the reference
     * accepts: `if (time <= 0 && time != FOREVER) throw`. */
    if (t <= 0 && t != -2) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "timeout must be positive or Alert.FOREVER");
    }
    /* Two or more game Commands make the Alert modal: the reference's
     * setTimeout() is then a no-op - it does not even store the timeout. */
    if (cmd_count(vm, self) >= 2) {
        return NJ_OK;
    }
    fput(vm, self, NJ_C_ALERT, F_AL_TIMEOUT, D_INT, t);
    fput(vm, self, NJ_C_ALERT, F_AL_INDEF, D_BOOL, (t < 0) ? 1 : 0);
    alert_timer_arm(vm, self, t);
    return NJ_OK;
}

NJFN(alert_getDefaultTimeout)
{
    ret->i = sget(vm, NJ_C_ALERT, "sDefaultTimeout", D_INT);
    return NJ_OK;
}

NJFN(alert_setDefaultTimeout)
{
    nj_s4 t = NJ_ARG_INT(args, 0);
    /* -2 and below are reserved; -1 and 0.. are accepted, as on a device. */
    if (t < -1) {
        return nj_throw(vm, "java/lang/IllegalArgumentException",
                        "illegal default timeout");
    }
    sput(vm, NJ_C_ALERT, "sDefaultTimeout", D_INT, t);
    return NJ_OK;
}

NJFN(alert_setIndicator)
{
    nj_ref self = NJ_THIS(args);
    nj_ref g = NJ_ARG_REF(args, 0);

    if (g) {
        if (!isa(vm, g, NJ_C_GAUGE)) {
            return nj_throw(vm, "java/lang/IllegalArgumentException",
                            "indicator must be a Gauge");
        }
        if (fget(vm, g, NJ_C_GAUGE, "gaInteractive", D_BOOL)) {
            return nj_throw(vm, "java/lang/IllegalArgumentException",
                            "indicator must be a non-interactive Gauge");
        }
    }
    rput(vm, self, NJ_C_ALERT, "alIndicator", NJ_C_GAUGE, g);
    return NJ_OK;
}

NJFN(alert_getIndicator)
{
    ret->r = rget(vm, NJ_THIS(args), NJ_C_ALERT, "alIndicator", NJ_C_GAUGE);
    return NJ_OK;
}

NJFN(alerttype_init)
{
    nj_ref self = NJ_THIS(args);
    fput(vm, self, NJ_C_ALERTTYPE, "atType", D_INT, NJ_ARG_INT(args, 0));
    return NJ_OK;
}

/* The no-argument form the compile stubs synthesise: an INFO alert type. */
NJFN(alerttype_init0)
{
    nj_ref self = NJ_THIS(args);
    fput(vm, self, NJ_C_ALERTTYPE, "atType", D_INT, 0);
    return NJ_OK;
}

NJFN(alerttype_getTypeName)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 t;

    /* The MIDP 2.0 form is static and takes the type; the instance form is
     * kept because the squash-court renderer and older MIDlets use it. */
    if (NJ_ARG_REF(args, 0)) {
        self = NJ_ARG_REF(args, 0);
    }
    t = fget(vm, self, NJ_C_ALERTTYPE, "atType", D_INT);
    {
        const char *name0;

    switch ((int)t) {
    case 1: name0 = "WARNING"; break;
    case 2: name0 = "ERROR"; break;
    case 3: name0 = "ALARM"; break;
    case 4: name0 = "CONFIRMATION"; break;
    default: name0 = "INFO"; break;
    }
    ret->r = nj_string_new(vm, name0);
    return ret->r ? NJ_OK : nj_throw_oom(vm);
    }
}

/*
 * AlertType.playSound(Display) must never fail: a device without audio simply
 * hears nothing.  When the port offers tone playback the alert gets a short
 * pattern, and a missing port is not an error.
 */
NJFN(alerttype_playSound)
{
    nj_ref self = NJ_THIS(args);
    nj_s4 t = fget(vm, self, NJ_C_ALERTTYPE, "atType", D_INT);
    nj_audio_tone tones[3];

    NJ_UNUSED(args);
    if (!vm->port || !vm->port->tone_play) {
        return NJ_OK;
    }
    switch ((int)t) {
    case 1:   /* WARNING */
        tones[0].freq_hz = 440; tones[0].duration_ms = 120;
        tones[1].freq_hz = 0;   tones[1].duration_ms = 60;
        tones[2].freq_hz = 440; tones[2].duration_ms = 120;
        return (vm->port->tone_play(vm->port->ud, tones, 3) == 0) ? NJ_OK : NJ_OK;
    case 2:   /* ERROR */
        tones[0].freq_hz = 220; tones[0].duration_ms = 400;
        return (vm->port->tone_play(vm->port->ud, tones, 1) == 0) ? NJ_OK : NJ_OK;
    case 3:   /* ALARM */
        tones[0].freq_hz = 880; tones[0].duration_ms = 200;
        tones[1].freq_hz = 0;   tones[1].duration_ms = 100;
        tones[2].freq_hz = 880; tones[2].duration_ms = 200;
        return (vm->port->tone_play(vm->port->ud, tones, 3) == 0) ? NJ_OK : NJ_OK;
    case 4:   /* CONFIRMATION */
        tones[0].freq_hz = 660; tones[0].duration_ms = 80;
        tones[1].freq_hz = 990; tones[1].duration_ms = 120;
        return (vm->port->tone_play(vm->port->ud, tones, 2) == 0) ? NJ_OK : NJ_OK;
    default:  /* INFO */
        tones[0].freq_hz = 1046; tones[0].duration_ms = 100;
        return (vm->port->tone_play(vm->port->ud, tones, 1) == 0) ? NJ_OK : NJ_OK;
    }
}

/* ================================================================== */
/* Class tables                                                        */
/* ================================================================== */
/* ------------------------------------------------------------------ */
/* com.nokia.mid.ui.DirectGraphics                                     */
/* ------------------------------------------------------------------ */
/*
 * Nokia's DirectGraphics is an INTERFACE and twelve of the titles collected
 * under tests/games call it.  The interface itself is declared next door in
 * nj_lib_nokia.c; the METHODS live here for two reasons.  This is the file
 * that can reach the nj_gfx primitives, and invokeinterface dispatches on the
 * receiver's runtime class - so the object DirectUtils.getDirectGraphics()
 * hands back is the Graphics itself, and for the call to resolve the methods
 * have to be on Graphics.
 *
 * Pixel formats below use the Nokia SDK's public numeric constants.
 */

NJFN(dg_setARGBColor)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    /* Nokia explicitly defines zero alpha as transparent, including subsequent
     * MIDP drawing. Graphics.setColor/setGrayScale restore opaque alpha. */
    nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 0));
    gfx_store(vm, self, &g);
    return NJ_OK;
}

NJFN(dg_getNativePixelFormat)
{
    nj_gfx g;
    nj_surface sc;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    ret->i = g.surf->format == NJ_PIXFMT_RGB565 ? 565
           : g.surf->format == NJ_PIXFMT_RGB888 ? 888 : 8888;
    return NJ_OK;
}

/* Nokia rotates counterclockwise, then flips the resulting image along
 * its destination axes. MIDP's eight transforms cover all combinations. */
NJFN(dg_drawImage)
{
    static const nj_u1 transforms[4][4] = {
        {NJ_TRANS_NONE, NJ_TRANS_MIRROR, NJ_TRANS_MIRROR_ROT180, NJ_TRANS_ROT180},
        {NJ_TRANS_ROT270, NJ_TRANS_MIRROR_ROT90, NJ_TRANS_MIRROR_ROT270, NJ_TRANS_ROT90},
        {NJ_TRANS_ROT180, NJ_TRANS_MIRROR_ROT180, NJ_TRANS_MIRROR, NJ_TRANS_NONE},
        {NJ_TRANS_ROT90, NJ_TRANS_MIRROR_ROT270, NJ_TRANS_MIRROR_ROT90, NJ_TRANS_ROT270}
    };
    nj_s4 manipulation = NJ_ARG_INT(args, 4);
    nj_s4 rotation = manipulation & ~0x6000;
    nj_ref img = NJ_ARG_REF(args, 0);
    int w, h;
    nj_value a[10];

    if (!img) return nj_throw(vm, "java/lang/NullPointerException", "image is null");
    if (rotation < 0 || rotation > 270 || rotation % 90 != 0)
        return nj_throw(vm, "java/lang/IllegalArgumentException", "invalid image manipulation");
    if (!img_dims(vm, img, &w, &h))
        return nj_throw(vm, "java/lang/IllegalArgumentException", "image has no dimensions");
    a[0].r = NJ_THIS(args);
    a[1].r = img;
    a[2].i = a[3].i = 0;
    a[4].i = w; a[5].i = h;
    a[6].i = transforms[rotation / 90][(manipulation >> 13) & 3];
    a[7] = args[1]; a[8] = args[2]; a[9] = args[3];
    return g_drawRegion(vm, th, a + 1, ret);
}

/* DG fills sample integer coordinates with half-open edges: top/left are
 * included, bottom/right excluded. Sorted crossings implement even-odd parity,
 * including concavities, retraced edges and self-intersections. */
static int dg_cross_compare(const void *a, const void *b)
{
    nj_s8 x = *(const nj_s8 *)a, y = *(const nj_s8 *)b;
    return (x > y) - (x < y);
}

/* ceil(x at y). Each coordinate difference is at most UINT32_MAX, so the
 * unsigned product fits uint64_t even when its signed equivalent would not. */
static nj_s8 dg_edge_ceil(nj_s4 x0, nj_s4 y0, nj_s4 x1, nj_s4 y1, nj_s8 y)
{
    nj_s8 dx;
    nj_u8 dy, t, product;
    if (y0 > y1) {
        nj_s4 swap = x0; x0 = x1; x1 = swap;
        swap = y0; y0 = y1; y1 = swap;
    }
    dx = (nj_s8)x1 - x0;
    dy = (nj_u8)((nj_s8)y1 - y0);
    t = (nj_u8)(y - y0);
    product = (nj_u8)(dx < 0 ? -dx : dx) * t;
    return dx < 0 ? (nj_s8)x0 - (nj_s8)(product / dy)
                  : (nj_s8)x0 + (nj_s8)(product / dy) + (product % dy != 0);
}

static nj_status dg_fill_poly(nj_vm *vm, nj_gfx *g,
                              const nj_s4 *xs, const nj_s4 *ys, nj_s4 n)
{
    nj_s8 ymin, ymax, y, *crossings;
    nj_s4 i, j;
    nj_u8 bytes = (nj_u8)(n > 0 ? n : 0) * sizeof(*crossings);
    if (n < 3 || g->clip_w <= 0 || g->clip_h <= 0 || !(g->color >> 24))
        return NJ_OK;
    ymin = ymax = ys[0];
    for (i = 1; i < n; ++i) {
        if (ys[i] < ymin) ymin = ys[i];
        if (ys[i] > ymax) ymax = ys[i];
    }
    ymin += g->translate_y; ymax += g->translate_y;
    if (ymin < g->clip_y) ymin = g->clip_y;
    if (ymax > (nj_s8)g->clip_y + g->clip_h) ymax = (nj_s8)g->clip_y + g->clip_h;
    if (ymin >= ymax) return NJ_OK;
    if (bytes > (nj_size)-1) return nj_throw_oom(vm);
    crossings = (nj_s8 *)nj_host_alloc(vm, (nj_size)bytes);
    if (!crossings) return nj_throw_oom(vm);
    for (y = ymin; y < ymax; ++y) {
        nj_s8 uy = y - g->translate_y;
        nj_s4 count = 0;
        for (i = 0, j = n - 1; i < n; j = i++) {
            if (((nj_s8)ys[i] <= uy && (nj_s8)ys[j] > uy) ||
                ((nj_s8)ys[j] <= uy && (nj_s8)ys[i] > uy))
                crossings[count++] = dg_edge_ceil(xs[i], ys[i], xs[j], ys[j], uy)
                                     + g->translate_x;
        }
        qsort(crossings, (size_t)count, sizeof(*crossings), dg_cross_compare);
        for (i = 0; i + 1 < count; i += 2) {
            nj_s8 left = crossings[i], right = crossings[i + 1];
            nj_gfx row = *g;
            if (left < g->clip_x) left = g->clip_x;
            if (right > (nj_s8)g->clip_x + g->clip_w)
                right = (nj_s8)g->clip_x + g->clip_w;
            if (left >= right) continue;
            row.translate_x = row.translate_y = 0;
            row.blend = 1; row.use_xor = 0;
            nj_gfx_fill_rect(&row, (int)left, (int)y, (int)(right - left), 1);
        }
    }
    nj_host_free(vm, crossings);
    return NJ_OK;
}

/* A closed outline is one coverage operation: shared vertices, retraced edges
 * and crossings must not blend a translucent source more than once. */
static void dg_mark_edge(nj_u1 *mask, const nj_gfx *g,
                          nj_s4 ux0, nj_s4 uy0, nj_s4 ux1, nj_s4 uy1)
{
    nj_s8 x0 = (nj_s8)ux0 + g->translate_x, y0 = (nj_s8)uy0 + g->translate_y;
    nj_s8 dx = (nj_s8)ux1 - ux0, dy = (nj_s8)uy1 - uy0;
    nj_s8 sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    nj_s8 ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    int horizontal = ax >= ay;
    nj_s8 major = horizontal ? ax : ay, minor = horizontal ? ay : ax;
    nj_s8 start = horizontal ? x0 : y0, sign = horizontal ? sx : sy;
    nj_s8 low = horizontal ? g->clip_x : g->clip_y;
    nj_s8 high = low + (horizontal ? g->clip_w : g->clip_h) - 1;
    nj_s8 first = sign > 0 ? low - start : start - high;
    nj_s8 last = sign > 0 ? high - start : start - low, k;
    if (first < 0) first = 0;
    if (last > major) last = major;
    for (k = first; k <= last; ++k) {
        nj_s8 step = major ? (nj_s8)(((nj_u8)minor * (nj_u8)k + (nj_u8)major / 2)
                                    / (nj_u8)major) : 0;
        nj_s8 x = x0 + sx * (horizontal ? k : step);
        nj_s8 y = y0 + sy * (horizontal ? step : k);
        nj_u8 bit;
        if (x < g->clip_x || x >= (nj_s8)g->clip_x + g->clip_w ||
            y < g->clip_y || y >= (nj_s8)g->clip_y + g->clip_h ||
            (g->stroke == NJ_STROKE_DOTTED && (k & 1))) continue;
        bit = (nj_u8)(y - g->clip_y) * (nj_u8)g->clip_w + (nj_u8)(x - g->clip_x);
        mask[bit >> 3] |= (nj_u1)(1u << (bit & 7));
    }
}

static nj_status dg_draw_poly(nj_vm *vm, nj_gfx *g,
                              const nj_s4 *xs, const nj_s4 *ys, nj_s4 n)
{
    nj_u1 *mask;
    nj_u8 pixels, bytes, bit;
    nj_s8 left, top, right, bottom;
    nj_s4 i;
    nj_gfx dev = *g;
    if (n <= 0 || g->clip_w <= 0 || g->clip_h <= 0 || !(g->color >> 24))
        return NJ_OK;
    left = right = xs[0]; top = bottom = ys[0];
    for (i = 1; i < n; ++i) {
        if (xs[i] < left) left = xs[i];
        if (xs[i] > right) right = xs[i];
        if (ys[i] < top) top = ys[i];
        if (ys[i] > bottom) bottom = ys[i];
    }
    left += g->translate_x; right += (nj_s8)g->translate_x + 1;
    top += g->translate_y; bottom += (nj_s8)g->translate_y + 1;
    if (left < g->clip_x) left = g->clip_x;
    if (top < g->clip_y) top = g->clip_y;
    if (right > (nj_s8)g->clip_x + g->clip_w) right = (nj_s8)g->clip_x + g->clip_w;
    if (bottom > (nj_s8)g->clip_y + g->clip_h) bottom = (nj_s8)g->clip_y + g->clip_h;
    if (left >= right || top >= bottom) return NJ_OK;
    dev.clip_x = (int)left; dev.clip_y = (int)top;
    dev.clip_w = (int)(right - left); dev.clip_h = (int)(bottom - top);
    pixels = (nj_u8)dev.clip_w * (nj_u8)dev.clip_h;
    bytes = (pixels + 7) / 8;
    if (bytes > (nj_size)-1) return nj_throw_oom(vm);
    mask = (nj_u1 *)nj_host_alloc(vm, (nj_size)bytes);
    if (!mask) return nj_throw_oom(vm);
    memset(mask, 0, (size_t)bytes);
    for (i = 0; i < n; ++i)
        dg_mark_edge(mask, &dev, xs[i], ys[i], xs[i + 1 < n ? i + 1 : 0],
                     ys[i + 1 < n ? i + 1 : 0]);
    dev.translate_x = dev.translate_y = 0;
    dev.blend = 1; dev.use_xor = 0;
    for (bit = 0; bit < pixels; ++bit) {
        if (mask[bit >> 3] & (1u << (bit & 7)))
            nj_gfx_pixel(&dev, dev.clip_x + (int)(bit % (nj_u8)dev.clip_w),
                          dev.clip_y + (int)(bit / (nj_u8)dev.clip_w));
    }
    nj_host_free(vm, mask);
    return NJ_OK;
}

NJFN(dg_fillTriangle)
{
    nj_gfx g;
    nj_surface sc;
    nj_s4 xs[3], ys[3];
    int i;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    for (i = 0; i < 3; ++i) {
        xs[i] = NJ_ARG_INT(args, 2 * i); ys[i] = NJ_ARG_INT(args, 2 * i + 1);
    }
    nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 6));
    return dg_fill_poly(vm, &g, xs, ys, 3);
}

/* Shared argument marshalling for the two polygon calls. */
static int dg_poly_args(nj_vm *vm, nj_value *args, nj_gfx *g,
                        nj_s4 **xs_out, nj_s4 **ys_out, nj_s4 *n_out)
{
    nj_ref xa = NJ_ARG_REF(args, 0);
    nj_s4 xoff = NJ_ARG_INT(args, 1);
    nj_ref ya = NJ_ARG_REF(args, 2);
    nj_s4 yoff = NJ_ARG_INT(args, 3);
    nj_s4 n = NJ_ARG_INT(args, 4);
    nj_s4 xlen = xa ? (nj_s4)xa->length : 0;
    nj_s4 ylen = ya ? (nj_s4)ya->length : 0;

    if (!xa || !ya) {
        return nj_throw(vm, "java/lang/NullPointerException", NULL) == NJ_OK;
    }
    if (xoff < 0 || yoff < 0 || n < 0 || xoff > xlen || yoff > ylen ||
        n > xlen - xoff || n > ylen - yoff) {
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException",
                        NULL) == NJ_OK;
    }
    *xs_out = (nj_s4 *)xa->u.bytes + xoff;
    *ys_out = (nj_s4 *)ya->u.bytes + yoff;
    *n_out = n;
    (void)g;
    return 1;
}

NJFN(dg_fillPolygon)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;
    nj_s4 *xs = NULL, *ys = NULL, n = 0;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    if (!dg_poly_args(vm, args, &g, &xs, &ys, &n)) {
        return NJ_ERR;
    }
    nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 5));
    return dg_fill_poly(vm, &g, xs, ys, n);
}

NJFN(dg_drawPolygon)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;
    nj_s4 *xs = NULL, *ys = NULL, n = 0;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    if (!dg_poly_args(vm, args, &g, &xs, &ys, &n)) {
        return NJ_ERR;
    }
    nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 5));
    return dg_draw_poly(vm, &g, xs, ys, n);
}

/* Nokia's formats are SDK literal values, not internal surface enums. */
static int dg_pixel_format(int elem, int fmt)
{
    if (elem == 4) return fmt == 888 || fmt == 8888;
    return fmt == 444 || fmt == 555 || fmt == 565 || fmt == 4444 || fmt == 1555;
}

/* Validate both ends before touching any pixels, including clipped draws.
 * Row starts are monotonic even for negative or overlapping scanlines. */
static nj_status dg_pixel_range(nj_vm *vm, nj_ref pixels, nj_s4 off,
                                nj_s4 scan, nj_s4 w, nj_s4 h)
{
    nj_s8 last, lo, hi;
    if (w == 0 || h == 0) return NJ_OK;
    last = (nj_s8)off + (nj_s8)(h - 1) * scan;
    lo = last < off ? last : off;
    hi = (last > off ? last : off) + w - 1;
    if (lo < 0 || hi >= (nj_s8)pixels->length)
        return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "pixel array range");
    return NJ_OK;
}

static nj_u4 dg_expand5(nj_u4 v) { return (v << 3) | (v >> 2); }
static nj_u4 dg_expand6(nj_u4 v) { return (v << 2) | (v >> 4); }

static nj_u4 dg_pixel_decode(nj_u4 v, int fmt)
{
    switch (fmt) {
    case 888: return v | 0xFF000000u;
    case 8888: return v;
    case 444: case 4444:
        return (fmt == 444 ? 0xFF000000u : ((v >> 12) & 15u) * 17u << 24)
             | (((v >> 8) & 15u) * 17u << 16)
             | (((v >> 4) & 15u) * 17u << 8) | ((v & 15u) * 17u);
    case 565:
        return 0xFF000000u | (dg_expand5((v >> 11) & 31u) << 16)
             | (dg_expand6((v >> 5) & 63u) << 8) | dg_expand5(v & 31u);
    default: /* 555 / 1555 */
        return (fmt == 555 || (v & 0x8000u) ? 0xFF000000u : 0u)
             | (dg_expand5((v >> 10) & 31u) << 16)
             | (dg_expand5((v >> 5) & 31u) << 8) | dg_expand5(v & 31u);
    }
}

static nj_u4 dg_pixel_encode(nj_u4 v, int fmt)
{
    switch (fmt) {
    case 888: return v & 0xFFFFFFu;
    case 8888: return v;
    case 444: case 4444:
        return (fmt == 444 ? 0u : (v >> 16) & 0xF000u)
             | ((v >> 12) & 0xF00u) | ((v >> 8) & 0xF0u) | ((v >> 4) & 15u);
    case 565:
        return ((v >> 8) & 0xF800u) | ((v >> 5) & 0x7E0u) | ((v >> 3) & 31u);
    default:
        return (fmt == 555 ? 0u : (v >> 16) & 0x8000u)
             | ((v >> 9) & 0x7C00u) | ((v >> 6) & 0x3E0u) | ((v >> 3) & 31u);
    }
}

static nj_status dg_draw_pixels(nj_vm *vm, nj_value *args, int elem)
{
    nj_ref px = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 2), scan = NJ_ARG_INT(args, 3);
    nj_s4 x = NJ_ARG_INT(args, 4), y = NJ_ARG_INT(args, 5);
    nj_s4 w = NJ_ARG_INT(args, 6), h = NJ_ARG_INT(args, 7);
    nj_s4 op = NJ_ARG_INT(args, 8), fmt = NJ_ARG_INT(args, 9);
    nj_s4 rot = op & ~0x6000;
    nj_gfx g;
    nj_surface sc;
    nj_s8 x0, y0, x1, y1, left, top, dx, dy;
    nj_s4 dw, dh;
    int alpha = NJ_ARG_INT(args, 1) != 0;
    if (!px) return nj_throw(vm, "java/lang/NullPointerException", "pixels is null");
    if (w < 0 || h < 0 || rot < 0 || rot > 270 || rot % 90 != 0 || !dg_pixel_format(elem, fmt))
        return nj_throw(vm, "java/lang/IllegalArgumentException", "pixel dimensions, manipulation or format");
    if (dg_pixel_range(vm, px, off, scan, w, h) != NJ_OK) return NJ_ERR;
    if (w == 0 || h == 0) return NJ_OK;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    dw = rot == 90 || rot == 270 ? h : w;
    dh = rot == 90 || rot == 270 ? w : h;
    left = (nj_s8)x + g.translate_x; top = (nj_s8)y + g.translate_y;
    x0 = left; y0 = top; x1 = left + dw; y1 = top + dh;
    if (x0 < g.clip_x) x0 = g.clip_x;
    if (y0 < g.clip_y) y0 = g.clip_y;
    if (x1 > (nj_s8)g.clip_x + g.clip_w) x1 = (nj_s8)g.clip_x + g.clip_w;
    if (y1 > (nj_s8)g.clip_y + g.clip_h) y1 = (nj_s8)g.clip_y + g.clip_h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g.surf->width) x1 = g.surf->width;
    if (y1 > g.surf->height) y1 = g.surf->height;
    /* Device coordinates are now bounded; keep every Java Graphics field.
     * Inverse-map only visible pixels, so huge clipped dimensions stay cheap. */
    g.translate_x = g.translate_y = 0;
    for (dy = y0; dy < y1; ++dy) for (dx = x0; dx < x1; ++dx) {
        nj_s8 u = dx - left, v = dy - top, sx, sy, at;
        nj_u4 color;
        if (op & 0x2000) u = dw - 1 - u;
        if (op & 0x4000) v = dh - 1 - v;
        switch (rot) {
        case 90: sx = w - 1 - v; sy = u; break;
        case 180: sx = w - 1 - u; sy = h - 1 - v; break;
        case 270: sx = v; sy = h - 1 - u; break;
        default: sx = u; sy = v; break;
        }
        at = (nj_s8)off + sy * scan + sx;
        color = elem == 4 ? ((const nj_u4 *)px->u.bytes)[at] : ((const nj_u2 *)px->u.bytes)[at];
        color = dg_pixel_decode(color, fmt);
        if (!alpha) color |= 0xFF000000u;
        nj_gfx_set_color(&g, color);
        nj_gfx_pixel(&g, (int)dx, (int)dy);
    }
    return NJ_OK;
}

NJFN(dg_drawPixels)
{
    return dg_draw_pixels(vm, args, 2);
}

/* Reads apply translation but not the Graphics clip. Reject rectangles that
 * leave the surface before writing anything: Nokia leaves that case unspecified. */
static nj_status dg_get_pixels(nj_vm *vm, nj_value *args, nj_value *ret, int elem)
{
    nj_ref dest = NJ_ARG_REF(args, 0);
    nj_s4 off = NJ_ARG_INT(args, 1), scan = NJ_ARG_INT(args, 2);
    nj_s4 x = NJ_ARG_INT(args, 3), y = NJ_ARG_INT(args, 4);
    nj_s4 w = NJ_ARG_INT(args, 5), h = NJ_ARG_INT(args, 6), fmt = NJ_ARG_INT(args, 7);
    nj_gfx g;
    nj_surface sc;
    nj_s8 left, top;
    nj_s4 row, col;
    (void)ret;
    if (!dest) return nj_throw(vm, "java/lang/NullPointerException", "pixels is null");
    if (x < 0 || y < 0 || w < 0 || h < 0 || !dg_pixel_format(elem, fmt))
        return nj_throw(vm, "java/lang/IllegalArgumentException", "pixel rectangle or format");
    if (dg_pixel_range(vm, dest, off, scan, w, h) != NJ_OK) return NJ_ERR;
    if (w == 0 || h == 0) return NJ_OK;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    left = (nj_s8)x + g.translate_x; top = (nj_s8)y + g.translate_y;
    if (left < 0 || top < 0 || left + w > g.surf->width || top + h > g.surf->height)
        return nj_throw(vm, "java/lang/IllegalArgumentException", "pixel rectangle leaves surface");
    for (row = 0; row < h; ++row) for (col = 0; col < w; ++col) {
        nj_s8 at = (nj_s8)off + (nj_s8)row * scan + col;
        nj_u4 v = dg_pixel_encode(nj_surface_get(g.surf, (int)left + col, (int)top + row), fmt);
        if (elem == 4) ((nj_u4 *)dest->u.bytes)[at] = v;
        else ((nj_u2 *)dest->u.bytes)[at] = (nj_u2)v;
    }
    return NJ_OK;
}

NJFN(dg_getPixels)
{
    nj_m3g_flush_why(vm, NJ_M3G_FLUSH_READBACK);   /* read only after queued 3D work commits */
    return dg_get_pixels(vm, args, ret, 2);
}

NJFN(dg_getPixelsInt)
{
    return dg_get_pixels(vm, args, ret, 4);
}

/* Triangle and polygon outlines share the same single-coverage joins. */
NJFN(dg_drawTriangle)
{
    nj_gfx g;
    nj_surface sc;
    nj_s4 xs[3], ys[3];
    int i;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    for (i = 0; i < 3; ++i) {
        xs[i] = NJ_ARG_INT(args, 2 * i); ys[i] = NJ_ARG_INT(args, 2 * i + 1);
    }
    nj_gfx_set_color(&g, (nj_u4)NJ_ARG_INT(args, 6));
    return dg_draw_poly(vm, &g, xs, ys, 3);
}

NJFN(dg_drawPixelsInt)
{
    return dg_draw_pixels(vm, args, 4);
}

/* Byte formats use pixel offsets, including when several pixels share a byte.
 * Vertical 1-bit pixels follow the Nokia UI 1.1 formula: pages of eight rows,
 * left-to-right bytes, top pixel in the LSB. Its formula divides by scanlength;
 * zero/negative vertical scanlength is deliberately rejected as unsupported. */
static int dg_byte_bits(int fmt)
{
    if (fmt == -1) return 1;
    if (fmt == 332) return 8;
    return fmt == 1 || fmt == 2 || fmt == 4 || fmt == 8 ? fmt : 0;
}

static nj_status dg_byte_range(nj_vm *vm, nj_ref arr, nj_s4 off,
                               nj_s4 scan, nj_s4 w, nj_s4 h, int fmt, int bits)
{
    nj_s8 lo, hi;
    if (w == 0 || h == 0) return NJ_OK;
    if (fmt == -1) {
        lo = off;
        hi = off < 0 ? -1 : (((nj_s8)off / scan + h - 1) / 8) * scan
                            + off % scan + w - 1;
        if (lo >= 0 && hi < (nj_s8)arr->length) return NJ_OK;
    } else {
        nj_s8 last = (nj_s8)off + (nj_s8)(h - 1) * scan;
        lo = last < off ? last : off;
        hi = (last > off ? last : off) + w - 1;
        /* Compare in pixels, avoiding multiplication of huge indices by bits. */
        if (lo >= 0 && hi < (nj_s8)arr->length * (8 / bits)) return NJ_OK;
    }
    return nj_throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "byte pixel array range");
}

static nj_s8 dg_byte_index(nj_s4 off, nj_s4 scan, nj_s8 x, nj_s8 y,
                           int fmt, int bits, int *shift)
{
    if (fmt == -1) {
        nj_s8 row = (nj_s8)off / scan + y;
        *shift = (int)(row % 8);
        return (row / 8) * scan + off % scan + x;
    } else {
        nj_s8 at = (nj_s8)off + y * scan + x;
        int per_byte = 8 / bits;
        *shift = 8 - bits - (int)(at % per_byte) * bits;
        return at / per_byte;
    }
}

static nj_u4 dg_byte_read(nj_ref arr, nj_s8 at, int shift, nj_u4 mask)
{
    return ((const nj_u1 *)arr->u.bytes)[at] >> shift & mask;
}

static void dg_byte_write(nj_ref arr, nj_s8 at, int shift, nj_u4 mask, nj_u4 value)
{
    nj_u1 *bytes = (nj_u1 *)arr->u.bytes;
    bytes[at] = (nj_u1)((bytes[at] & ~(mask << shift)) | (value << shift));
}

static nj_u4 dg_byte_color(nj_u4 value, int fmt, nj_u4 max)
{
    if (fmt == 332)
        return 0xFF000000u | (((value >> 5) * 255u / 7u) << 16)
             | ((((value >> 2) & 7u) * 255u / 7u) << 8) | ((value & 3u) * 85u);
    /* Nokia gray values describe ink density: zero is white, max is black. */
    value = 255u - value * 255u / max;
    return 0xFF000000u | value << 16 | value << 8 | value;
}

NJFN(dg_drawPixelsBytes)
{
    nj_ref px = NJ_ARG_REF(args, 0), mask = NJ_ARG_REF(args, 1);
    nj_s4 off = NJ_ARG_INT(args, 2), scan = NJ_ARG_INT(args, 3);
    nj_s4 x = NJ_ARG_INT(args, 4), y = NJ_ARG_INT(args, 5);
    nj_s4 w = NJ_ARG_INT(args, 6), h = NJ_ARG_INT(args, 7);
    nj_s4 op = NJ_ARG_INT(args, 8), fmt = NJ_ARG_INT(args, 9);
    nj_s4 rot = op & ~0x6000, dw, dh;
    int bits = dg_byte_bits(fmt);
    nj_u4 max;
    nj_gfx g;
    nj_surface sc;
    nj_s8 left, top, x0, y0, x1, y1, dx, dy;
    if (!px) return nj_throw(vm, "java/lang/NullPointerException", "pixels is null");
    if (!bits || w < 0 || h < 0 || rot < 0 || rot > 270 || rot % 90 != 0
        || (fmt == -1 && scan <= 0))
        return nj_throw(vm, "java/lang/IllegalArgumentException", "byte pixel dimensions, manipulation or format");
    if (dg_byte_range(vm, px, off, scan, w, h, fmt, bits) != NJ_OK) return NJ_ERR;
    if (mask && dg_byte_range(vm, mask, off, scan, w, h, fmt, bits) != NJ_OK) return NJ_ERR;
    if (w == 0 || h == 0) return NJ_OK;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    max = (1u << bits) - 1u;
    dw = rot == 90 || rot == 270 ? h : w;
    dh = rot == 90 || rot == 270 ? w : h;
    left = (nj_s8)x + g.translate_x; top = (nj_s8)y + g.translate_y;
    x0 = left; y0 = top; x1 = left + dw; y1 = top + dh;
    if (x0 < g.clip_x) x0 = g.clip_x;
    if (y0 < g.clip_y) y0 = g.clip_y;
    if (x1 > (nj_s8)g.clip_x + g.clip_w) x1 = (nj_s8)g.clip_x + g.clip_w;
    if (y1 > (nj_s8)g.clip_y + g.clip_h) y1 = (nj_s8)g.clip_y + g.clip_h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g.surf->width) x1 = g.surf->width;
    if (y1 > g.surf->height) y1 = g.surf->height;
    /* Only traverse visible destination pixels, even for huge or sparse input.
     * All temporary state stays local; the Graphics current color is preserved. */
    g.translate_x = g.translate_y = 0;
    for (dy = y0; dy < y1; ++dy) for (dx = x0; dx < x1; ++dx) {
        nj_s8 u = dx - left, v = dy - top, sx, sy, at;
        nj_u4 color;
        int shift;
        if (op & 0x2000) u = dw - 1 - u;
        if (op & 0x4000) v = dh - 1 - v;
        switch (rot) {
        case 90: sx = w - 1 - v; sy = u; break;
        case 180: sx = w - 1 - u; sy = h - 1 - v; break;
        case 270: sx = v; sy = h - 1 - u; break;
        default: sx = u; sy = v; break;
        }
        at = dg_byte_index(off, scan, sx, sy, fmt, bits, &shift);
        color = dg_byte_color(dg_byte_read(px, at, shift, max), fmt, max);
        if (mask) color = (color & 0xFFFFFFu) | (dg_byte_read(mask, at, shift, max) * 255u / max << 24);
        nj_gfx_set_color(&g, color);
        nj_gfx_pixel(&g, (int)dx, (int)dy);
    }
    return NJ_OK;
}

static nj_status dg_get_pixels_bytes(nj_vm *vm, nj_value *args)
{
    nj_ref dest = NJ_ARG_REF(args, 0), mask = NJ_ARG_REF(args, 1);
    nj_s4 off = NJ_ARG_INT(args, 2), scan = NJ_ARG_INT(args, 3);
    nj_s4 x = NJ_ARG_INT(args, 4), y = NJ_ARG_INT(args, 5);
    nj_s4 w = NJ_ARG_INT(args, 6), h = NJ_ARG_INT(args, 7), fmt = NJ_ARG_INT(args, 8);
    int bits = dg_byte_bits(fmt);
    nj_u4 max;
    nj_gfx g;
    nj_surface sc;
    nj_s8 left, top;
    nj_s4 row, col;
    if (!dest) return nj_throw(vm, "java/lang/NullPointerException", "pixels is null");
    if (!bits || x < 0 || y < 0 || w < 0 || h < 0 || (fmt == -1 && scan <= 0))
        return nj_throw(vm, "java/lang/IllegalArgumentException", "byte pixel rectangle or format");
    if (dg_byte_range(vm, dest, off, scan, w, h, fmt, bits) != NJ_OK) return NJ_ERR;
    if (mask && dg_byte_range(vm, mask, off, scan, w, h, fmt, bits) != NJ_OK) return NJ_ERR;
    if (w == 0 || h == 0) return NJ_OK;
    if (!gfx_load(vm, NJ_THIS(args), &g, &sc)) return NJ_ERR;
    left = (nj_s8)x + g.translate_x; top = (nj_s8)y + g.translate_y;
    if (left < 0 || top < 0 || left + w > g.surf->width || top + h > g.surf->height)
        return nj_throw(vm, "java/lang/IllegalArgumentException", "pixel rectangle leaves surface");
    max = (1u << bits) - 1u;
    for (row = 0; row < h; ++row) for (col = 0; col < w; ++col) {
        nj_u4 color = nj_surface_get(g.surf, (int)left + col, (int)top + row);
        nj_u4 r = (color >> 16) & 255u, green = (color >> 8) & 255u, b = color & 255u;
        nj_u4 value, a;
        nj_s8 at;
        int shift;
        if (fmt == 332) value = (r & 0xE0u) | ((green >> 3) & 0x1Cu) | (b >> 6);
        else value = (255u - ((r * 77u + green * 151u + b * 28u) >> 8)) >> (8 - bits);
        at = dg_byte_index(off, scan, col, row, fmt, bits, &shift);
        dg_byte_write(dest, at, shift, max, value);
        if (mask) {
            a = g.surf == &vm->screen ? 255u : color >> 24;
            value = a * max / 255u;
            if (a && !value) value = 1; /* Nonzero source alpha stays nonzero. */
            dg_byte_write(mask, at, shift, max, value);
        }
    }
    return NJ_OK;
}

NJFN(dg_getPixelsBytes)
{
    return dg_get_pixels_bytes(vm, args);
}

/*
 * getAlphaComponent(): the alpha channel the direct colour draws with.  The
 * DirectGraphics colour is ARGB, so this is its top byte - a game saves the
 * blend it had and puts it back afterwards.
 */
NJFN(dg_getAlphaComponent)
{
    nj_ref self = NJ_THIS(args);
    nj_gfx g;
    nj_surface sc;

    if (!gfx_load(vm, self, &g, &sc)) {
        return NJ_ERR;
    }
    ret->i = (nj_s4)((nj_gfx_get_color(&g) >> 24) & 0xFFu);
    return NJ_OK;
}

#define M(name, desc, flags) { name, desc, flags }
#define FLD(name, desc, flags) { name, desc, flags }

/* ---- Image ---- */
static const nj_builtin_field image_fields[] = {
    FLD(F_IMG_W,    D_INT,    0),
    FLD(F_IMG_H,    D_INT,    0),
    FLD(F_IMG_PX,   D_INTARR, 0),
    FLD(F_IMG_MUT,  D_BOOL,   0)
};

static const nj_builtin_method image_methods[] = {
    M("<init>", "()V", 0),
    M("createImage", "(II)L" NJ_C_IMAGE ";",                   NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "([BII)L" NJ_C_IMAGE ";",                 NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "([BIII)L" NJ_C_IMAGE ";",                NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "(Ljava/lang/String;)L" NJ_C_IMAGE ";",   NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "(L" NJ_C_IMAGE ";)L" NJ_C_IMAGE ";", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "(Ljava/io/InputStream;)L" NJ_C_IMAGE ";", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "(IIIIII)L" NJ_C_IMAGE ";", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createImage", "(L" NJ_C_IMAGE ";IIIII)L" NJ_C_IMAGE ";", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("createRGBImage", "([IIIZ)L" NJ_C_IMAGE ";",             NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getWidth",  "()I",  0),
    M("getHeight", "()I",  0),
    M("isMutable", "()Z",  0),
    M("getGraphics", "()L" NJ_C_GRAPHICS ";", 0),
    M("getRGB", "([IIIIIII)V", 0)
};

/* ---- Font ---- */
static const nj_builtin_field font_fields[] = {
    FLD("sCache",   D_OBJARR, NJ_ACC_STATIC),
    FLD("sDefault", D_FONT,   NJ_ACC_STATIC),
    FLD(F_FONT_FACE,  D_INT,  0),
    FLD(F_FONT_STYLE, D_INT,  0),
    FLD(F_FONT_SIZE,  D_INT,  0),
    /* The MIDP face/style/size constants are static finals, filled in by
     * nj_lcdui_late_init() because a builtin class has no ConstantValue. */
    FLD("FACE_SYSTEM",       D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("FACE_MONOSPACED",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("FACE_MONOSPACE",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("FACE_PROPORTIONAL", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("STYLE_PLAIN",       D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("STYLE_BOLD",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("STYLE_ITALIC",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("STYLE_UNDERLINED",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SIZE_SMALL",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SIZE_MEDIUM",       D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SIZE_LARGE",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method font_methods[] = {
    M("<init>", "()V", 0),
    M("getFont",          "(I)L" NJ_C_FONT ";",         NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getFont",          "(III)L" NJ_C_FONT ";",       NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getDefaultFont",   "()L" NJ_C_FONT ";",          NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getFace",          "()I", 0),
    M("getStyle",         "()I", 0),
    M("getSize",          "()I", 0),
    M("isPlain",          "()Z", 0),
    M("isBold",           "()Z", 0),
    M("isItalic",         "()Z", 0),
    M("isUnderlined",     "()Z", 0),
    M("getHeight",        "()I", 0),
    M("getBaselinePosition", "()I", 0),
    M("getAscent",        "()I", 0),
    M("getDescent",       "()I", 0),
    M("charWidth",        "(C)I", 0),
    M("charsWidth",       "([CII)I", 0),
    M("stringWidth",      "(Ljava/lang/String;)I", 0),
    M("substringWidth",   "(Ljava/lang/String;II)I", 0)
};

/* ---- Graphics ---- */
static const nj_builtin_field graphics_fields[] = {
    FLD(F_G_TGT,    D_IMAGE, 0),
    FLD(F_G_TX,     D_INT, 0),
    FLD(F_G_TY,     D_INT, 0),
    FLD(F_G_CX,     D_INT, 0),
    FLD(F_G_CY,     D_INT, 0),
    FLD(F_G_CW,     D_INT, 0),
    FLD(F_G_CH,     D_INT, 0),
    FLD(F_G_COLOR,  D_INT, 0),
    FLD(F_G_BLEND,  D_INT, 0),
    FLD(F_G_STROKE, D_INT, 0),
    FLD(F_G_FONT,   D_FONT, 0),
    FLD(F_G_XOR,    D_INT, 0),
    FLD(F_G_XORC,   D_INT, 0),
    /* MIDP 2.0 constants. */
    FLD("HCENTER",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("VCENTER",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LEFT",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("RIGHT",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TOP",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("BOTTOM",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("BASELINE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SOLID",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DOTTED",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method graphics_methods[] = {
    /*
     * Two constructors.  (Image) is the one Image.getGraphics() and the paint
     * machinery use.  ()V exists because a Graphics is a serialised nj_gfx and
     * the game package builds one field by field for a Canvas buffer; it leaves
     * gTarget null, which means "the display".
     */
    M("<init>", "(L" NJ_C_IMAGE ";)V", 0),
    M("<init>", "()V", 0),
    M("translate",      "(II)V", 0),
    M("getTranslateX",  "()I", 0),
    M("getTranslateY",  "()I", 0),
    M("setClip",        "(IIII)V", 0),
    M("clipRect",       "(IIII)V", 0),
    M("getClipX",       "()I", 0),
    M("getClipY",       "()I", 0),
    M("getClipWidth",   "()I", 0),
    M("getClipHeight",  "()I", 0),
    M("setColor",       "(I)V", 0),
    M("setColor",       "(III)V", 0),
    M("getColor",       "()I", 0),
    M("getRedComponent",   "()I", 0),
    M("getGreenComponent", "()I", 0),
    M("getBlueComponent",  "()I", 0),
    M("getAlphaComponent", "()I", 0),
    M("setAlpha",       "(I)V", 0),
    M("getAlpha",       "()I", 0),
    M("getGrayScale",   "()I", 0),
    M("setGrayScale",   "(I)V", 0),
    M("setBlendMode",   "(I)V", 0),
    M("getBlendMode",   "()I", 0),
    M("setStrokeStyle", "(I)V", 0),
    M("getStrokeStyle", "()I", 0),
    M("setFont",        "(L" NJ_C_FONT ";)V", 0),
    M("getFont",        "()L" NJ_C_FONT ";", 0),
    M("setXORMode",     "(Z)V", 0),
    M("setXORMode",     "(L" NJ_C_GRAPHICS ";)V", 0),
    M("drawLine",       "(IIII)V", 0),
    M("drawRect",       "(IIII)V", 0),
    M("fillRect",       "(IIII)V", 0),
    M("drawRoundRect",  "(IIIIII)V", 0),
    M("fillRoundRect",  "(IIIIII)V", 0),
    M("drawArc",        "(IIIIII)V", 0),
    M("fillArc",        "(IIIIII)V", 0),
    M("drawTriangle",   "(IIIIII)V", 0),
    M("fillTriangle",   "(IIIIII)V", 0),
    M("drawString",     "(Ljava/lang/String;III)V", 0),
    M("drawString",     "(Ljava/lang/String;II)V", 0),
    M("drawSubstring",  "(Ljava/lang/String;IIIII)V", 0),
    M("drawChars",      "([CIIIII)V", 0),
    M("drawChar",       "(CIII)V", 0),
    M("drawImage",      "(L" NJ_C_IMAGE ";III)V", 0),
    /* MIDP 2.0: drawRegion(Image, x_src, y_src, w, h, transform, x_dest,
     * y_dest, anchor).  The compile stubs also declare a 10-argument variant;
     * it is accepted and treated as the same operation. */
    M("drawRegion",     "(L" NJ_C_IMAGE ";IIIIIIII)V", 0),
    M("drawRegion",     "(L" NJ_C_IMAGE ";IIIIIIIII)V", 0),
    M("drawRGB",        "([IIIIIIIZ)V", 0),
    M("copyArea",       "(IIIIIII)V", 0),
    M("getDisplayColor", "(I)I", 0),

    /* com.nokia.mid.ui.DirectGraphics, reached through the interface. */
    M("setARGBColor",         "(I)V",   NJ_ACC_PUBLIC),
    M("getNativePixelFormat", "()I",    NJ_ACC_PUBLIC),
    M("drawImage",  "(L" NJ_C_IMAGE ";IIII)V", NJ_ACC_PUBLIC),
    M("fillTriangle", "(IIIIIII)V",     NJ_ACC_PUBLIC),
    M("drawTriangle", "(IIIIIII)V",     NJ_ACC_PUBLIC),
    M("drawPolygon", "([II[IIII)V",     NJ_ACC_PUBLIC),
    M("fillPolygon", "([II[IIII)V",     NJ_ACC_PUBLIC),
    M("drawPixels",  "([SZIIIIIIII)V",  NJ_ACC_PUBLIC),
    M("getPixels",   "([SIIIIIII)V",    NJ_ACC_PUBLIC),
    M("getPixels",      "([IIIIIIII)V", NJ_ACC_PUBLIC),
    M("drawPixels",        "([IZIIIIIIII)V", NJ_ACC_PUBLIC),
    M("drawPixels",        "([B[BIIIIIIII)V", NJ_ACC_PUBLIC),
    M("getPixels",         "([B[BIIIIIII)V",  NJ_ACC_PUBLIC),
    M("getAlphaComponent", "()I",              NJ_ACC_PUBLIC),
};

/* ---- Displayable / Canvas ---- */
/*
 * The paint-target storage lives on DISPLAYABLE, not on Canvas.
 *
 * The frame painter needs somewhere to compose a Form, List, TextBox or Alert
 * before blitting it to the screen, and it used to call the Canvas-scoped
 * accessor for all of them.  On anything that is not a Canvas the field lookup
 * fails, the write goes nowhere, and the painter allocates a fresh
 * screen-sized image EVERY FRAME - 307 KB per frame at 240x320x4.  The heap
 * thrashes, img_alloc eventually fails, nj_midp_paint returns an error and the
 * displayable is never presented at all: a blank screen with no exception
 * anywhere.  That is exactly how maze.jar (whose first screen is a List) failed
 * while every unit test, which renders once or twice, passed.
 */
static const nj_builtin_field displayable_fields[] = {
    FLD(F_C_BUFFER,   D_IMAGE,  0),
    FLD(F_C_WIDTH,    D_INT,    0),
    FLD(F_C_HEIGHT,   D_INT,    0),
    FLD(F_D_TITLE,    D_STR,    0),
    FLD(F_D_TICKER,   D_TICKER, 0),
    FLD(F_D_LISTENER, D_CL,     0),
    FLD(F_D_COMMANDS, D_VECTOR, 0),
    FLD(F_D_FULL,     D_BOOL,   0),
    FLD(F_D_KEYCHAR,  D_INT,    0)
};

static const nj_builtin_method displayable_methods[] = {
    M("<init>",           "()V", 0),
    M("getWidth",         "()I", 0),
    M("getHeight",        "()I", 0),
    M("getTitle",         "()Ljava/lang/String;", 0),
    M("setTitle",         "(Ljava/lang/String;)V", 0),
    M("getTicker",        "()L" NJ_C_TICKER ";", 0),
    M("setTicker",        "(L" NJ_C_TICKER ";)V", 0),
    M("addCommand",       "(L" NJ_C_COMMAND ";)V", 0),
    M("removeCommand",    "(L" NJ_C_COMMAND ";)V", 0),
    M("setCommandListener", "(L" NJ_C_COMMANDLISTENER ";)V", 0),
    M("getCommandListener", "()L" NJ_C_COMMANDLISTENER ";", 0),
    M("isShown",          "()Z", 0),
    M("sizeChanged",      "(II)V", 0),
    /*
     * Canvas declares getKeyName() static (MIDP 2.0); this instance alias is
     * kept so bytecode compiled against a profile that called it virtually
     * still resolves.  Both conventions answer the same native.
     */
    M("getKeyName",       "(I)Ljava/lang/String;", 0),
    M("getKeyChar",       "()I", 0),
    M("setFullScreenMode", "(Z)V", 0),
    M("isFullScreenMode", "()Z", 0)
};

static const nj_builtin_field canvas_fields[] = {
    FLD(F_C_KEYS,    D_INT,   0),
    FLD(NJ_F_C_HELD, D_INT,   0),
    FLD(F_C_VISIBLE, D_BOOL,  0),
    FLD(F_C_PRESSED, D_BOOL,  0),
    FLD(NJ_F_C_ITEMS, D_VECTOR, 0),
    FLD(F_C_SIZEW,   D_INT,   0),
    FLD(F_C_SIZEH,   D_INT,   0),
    FLD("KEY_NUM0",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM1",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM2",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM3",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM4",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM5",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM6",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM7",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM8",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_NUM9",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_STAR",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_POUND",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_UP",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_DOWN",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_LEFT",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_RIGHT",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_FIRE",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_SOFTKEY1", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_SOFTKEY2", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_SOFTKEY3", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("UP",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DOWN",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LEFT",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("RIGHT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("FIRE",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("GAME_A", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("GAME_B", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("GAME_C", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("GAME_D", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

/*
 * Canvas declares the event methods ABSTRACT, exactly as MIDP specifies.  A
 * game's subclass overrides them; a Canvas whose paint() is never overridden
 * raises AbstractMethodError instead of quietly drawing nothing.
 */
static const nj_builtin_method canvas_methods[] = {
    M("<init>",            "()V", 0),
    M("paint",             "(L" NJ_C_GRAPHICS ";)V", NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT),
    /*
     * The input callbacks are CONCRETE and empty in MIDP, not abstract.
     *
     * Only paint() is abstract on Canvas.  Declaring these abstract makes a
     * game that handles only, say, keyPressed fail with AbstractMethodError the
     * first time the user presses a key - which is what happened to the second
     * third-party game in the corpus.  A game overriding none of them is
     * perfectly legal and simply ignores input.
     */
    M("keyPressed",        "(I)V", NJ_ACC_PUBLIC),
    M("keyReleased",       "(I)V", NJ_ACC_PUBLIC),
    M("keyRepeated",       "(I)V", NJ_ACC_PUBLIC),
    M("pointerPressed",    "(II)V", NJ_ACC_PUBLIC),
    M("pointerReleased",   "(II)V", NJ_ACC_PUBLIC),
    M("pointerDragged",    "(II)V", NJ_ACC_PUBLIC),
    M("showNotify",        "()V", 0),
    M("hideNotify",        "()V", 0),
    M("drawNotify",        "()V", 0),
    M("getWidth",          "()I", 0),
    M("getHeight",         "()I", 0),
    M("isDoubleBuffered",  "()Z", 0),
    M("hasPointerEvents",  "()Z", 0),
    M("hasPointerMotionEvents", "()Z", 0),
    M("hasRepeatEvents",   "()Z", 0),
    /* MIDP instance methods: consume the receiver and skip it when passing
     * arguments to their native implementations. */
    /* MIDP 2.0 declares these three static; a game that calls
     * Canvas.getGameAction(key) with invokestatic must resolve here. */
    M("getGameAction",     "(I)I", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getKeyCode",        "(I)I", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("getKeyName",        "(I)Ljava/lang/String;", NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    /* The real MIDP declarations are instance methods, and a Canvas subclass
     * that implements an interface through the inherited getGameAction()
     * (Pro Snowboard's `v implements s`) is resolved by name walking the
     * receiver's class chain - which skips statics.  Keep the static entries
     * above for the obfuscated games that emit invokevirtual and rely on the
     * linker's instance-then-static fallback, and add the instance entries
     * here so interface dispatch finds them. */
    M("getGameAction",     "(I)I", NJ_ACC_PUBLIC),
    M("getKeyCode",        "(I)I", NJ_ACC_PUBLIC),
    M("getKeyName",        "(I)Ljava/lang/String;", NJ_ACC_PUBLIC),
    M("repaint",           "()V", 0),
    M("repaint",           "(IIII)V", 0),
    M("serviceRepaints",   "()V", 0),
    M("setFullScreenMode", "(Z)V", 0)
};

/* ---- Command / Ticker ---- */
static const nj_builtin_field command_fields[] = {
    FLD("cmdType",     D_INT, 0),
    FLD("cmdLabel",    D_STR, 0),
    FLD("cmdPriority", D_INT, 0),
    FLD("cmdLongLabel", D_INT, 0),
    FLD("cmdLong",     D_STR, 0),
    FLD("cmdMnemonic", D_INT, 0),
    FLD("SCREEN", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("BACK",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("CANCEL", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("OK",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("HELP",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("STOP",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("EXIT",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("ITEM",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PRIORITY_1", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PRIORITY_2", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method command_methods[] = {
    M("<init>", "(Ljava/lang/String;II)V", 0),
    M("<init>", "(Ljava/lang/String;III)V", 0),
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", 0),
    M("getCommandType", "()I", 0),
    M("getLabel",       "()Ljava/lang/String;", 0),
    M("getLongLabel",   "()Ljava/lang/String;", 0),
    M("getPriority",    "()I", 0),
    M("compareTo",      "(L" NJ_C_COMMAND ";)I", 0)
};

static const nj_builtin_field ticker_fields[] = {
    FLD("tkString", D_STR, 0),
    FLD("tkPhase",  D_INT, 0)
};

static const nj_builtin_method ticker_methods[] = {
    M("<init>",    "(Ljava/lang/String;)V", 0),
    M("getString", "()Ljava/lang/String;", 0),
    M("setString", "(Ljava/lang/String;)V", 0)
};

/* ---- Item and friends ---- */
static const nj_builtin_field item_fields[] = {
    FLD("itLabel",       D_STR,   0),
    FLD("itLayout",      D_INT,   0),
    FLD("itPrefW",       D_INT,   0),
    FLD("itPrefH",       D_INT,   0),
    FLD("itCmdType",     D_INT,   0),
    FLD("itDefaultCmd",  D_CMD,   0),
    FLD("itCmdListener", D_ICL,   0),
    FLD("itOwner",       D_FORM,  0),
    FLD("itImage",       D_IMAGE, 0),
    FLD("itGraphics",    D_GFX,   0),
    FLD("LAYOUT_DEFAULT",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_LEFT",       D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_RIGHT",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_CENTER",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_TOP",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_BOTTOM",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_VCENTER",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_NEWLINE_BEFORE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_NEWLINE_AFTER",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_SHRINK",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_VSHRINK",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_EXPAND",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_VEXPAND",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_2",          D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method item_methods[] = {
    M("<init>", "()V", 0),
    M("getLabel",       "()Ljava/lang/String;", 0),
    M("setLabel",       "(Ljava/lang/String;)V", 0),
    M("getLayout",      "()I", 0),
    M("setLayout",      "(I)V", 0),
    M("addCommand",     "(L" NJ_C_COMMAND ";)V", 0),
    M("removeCommand",  "(L" NJ_C_COMMAND ";)V", 0),
    M("setItemCommandListener", "(L" NJ_C_ITEMCOMMANDLISTENER ";)V", 0),
    M("getItemCommandListener", "()L" NJ_C_ITEMCOMMANDLISTENER ";", 0),
    M("setPreferredSize", "(II)V", 0),
    M("getMinimumWidth",  "()I", 0),
    M("getMinimumHeight", "()I", 0),
    M("getPreferredWidth",  "()I", 0),
    M("getPreferredHeight", "()I", 0),
    M("notifyStateChanged", "()V", 0),
    M("setDefaultCommand",  "(L" NJ_C_COMMAND ";)V", 0),
    M("getDefaultCommand",  "()L" NJ_C_COMMAND ";", 0),
    /* Rendering contract: abstract, so every Item answers. */
    M("njText",   "()Ljava/lang/String;", NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT),
    M("njHeight", "(I)I",                 NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT),
    M("njSelected", "(I)Ljava/lang/String;", 0)
};

static const nj_builtin_field stringitem_fields[] = {
    FLD("siText", D_STR, 0),
    FLD("siMode", D_INT, 0),
    FLD("siFont", D_FONT, 0),
    FLD("siCmd",  D_CMD, 0),
    FLD("PLAIN",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("HYPERLINK", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("BUTTON",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method stringitem_methods[] = {
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;)V", 0),
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;I)V", 0),
    M("getText", "()Ljava/lang/String;", 0),
    M("getFont", "()L" NJ_C_FONT ";", 0),
    M("setFont", "(L" NJ_C_FONT ";)V", 0),
    M("setText", "(Ljava/lang/String;)V", 0),
    M("getAppearanceMode", "()I", 0),
    M("addCommand",    "(L" NJ_C_COMMAND ";)V", 0),
    M("removeCommand", "(L" NJ_C_COMMAND ";)V", 0),
    M("setItemCommandListener", "(L" NJ_C_ITEMCOMMANDLISTENER ";)V", 0),
    M("getItemCommandListener", "()L" NJ_C_ITEMCOMMANDLISTENER ";", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

static const nj_builtin_field customitem_fields[] = {
    FLD("ciPrefW",    D_INT,   0),
    FLD("ciPrefH",    D_INT,   0),
    FLD("ciContentW", D_INT,   0),
    FLD("ciContentH", D_INT,   0),
    FLD("ciMods",     D_INT,   0),
    FLD("ciImage",    D_IMAGE, 0),
    FLD("ciGraphics", D_GFX,   0),
    FLD("NONE",               D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TRAVERSE_HORIZONTAL", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TRAVERSE_VERTICAL",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_PRESS",          D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_RELEASE",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("KEY_REPEAT",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("POINTER_PRESS",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("POINTER_RELEASE",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("POINTER_DRAG",       D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method customitem_methods[] = {
    M("<init>", "(Ljava/lang/String;)V", 0),
    M("paint", "(L" NJ_C_GRAPHICS ";II)V", 0),
    M("getPrefContentWidth",  "(I)I", 0),
    M("getPrefContentHeight", "(I)I", 0),
    M("getMinContentWidth",   "()I", 0),
    M("getMinContentHeight",  "()I", 0),
    M("getContentWidth",      "()I", 0),
    M("getContentHeight",     "()I", 0),
    M("sizeChanged", "(II)V", 0),
    M("repaint",     "()V", 0),
    M("invalidate",  "()V", 0),
    M("setPreferredSize", "(II)V", 0),
    M("getInteractionModes", "()I", 0),
    M("traverse", "(III[I)Z", 0),
    M("traverseOut", "()V", 0),
    /* Item.getGameAction() is also exposed by CustomItem in MIDP 2.0. */
    M("getGameAction", "(I)I", NJ_ACC_PUBLIC),
    M("isFocusable", "()Z", 0),
    M("keyPressed",  "(I)V", 0),
    M("keyReleased", "(I)V", 0),
    M("keyRepeated", "(I)V", 0),
    M("pointerPressed",  "(II)V", 0),
    M("pointerReleased", "(II)V", 0),
    M("pointerDragged",  "(II)V", 0),
    /* The Item rendering contract, implemented here for the default base. */
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0),
    M("njDraw",   "(L" NJ_C_GRAPHICS ";IIIZ)I", 0)
};

static const nj_builtin_field imageitem_fields[] = {
    FLD("iiImage",  D_IMAGE, 0),
    FLD("iiAlt",    D_STR,   0),
    FLD("iiAlt2",   D_STR,   0),
    FLD("iiLayout", D_INT,   0),
    FLD("iiAppearance", D_INT, 0),
    FLD("LAYOUT_DEFAULT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_LEFT",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_RIGHT",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_CENTER",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_NEWLINE_BEFORE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("LAYOUT_NEWLINE_AFTER",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method imageitem_methods[] = {
    M("<init>", "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;)V", 0),
    M("<init>", "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;I)V", 0),
    M("getImage",   "()L" NJ_C_IMAGE ";", 0),
    M("setImage",   "(L" NJ_C_IMAGE ";)V", 0),
    M("getAltText", "()Ljava/lang/String;", 0),
    M("setAltText", "(Ljava/lang/String;)V", 0),
    M("setLayout",  "(I)V", 0),
    M("getAppearanceMode", "()I", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

static const nj_builtin_field gauge_fields[] = {
    FLD("gaLabel",       D_STR, 0),
    FLD("gaValue",       D_INT, 0),
    FLD("gaMax",         D_INT, 0),
    FLD("gaInteractive", D_BOOL, 0),
    FLD("INDEFINITE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("CONTINUOUS_IDLE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INCREMENTAL_IDLE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("CONTINUOUS_RUNNING", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INCREMENTAL_UPDATING", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method gauge_methods[] = {
    M("<init>", "(Ljava/lang/String;ZII)V", 0),
    M("setValue",    "(I)V", 0),
    M("getValue",    "()I", 0),
    M("setMaxValue", "(I)V", 0),
    M("getMaxValue", "()I", 0),
    M("isInteractive", "()Z", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

static const nj_builtin_field choicegroup_fields[] = {
    FLD("cgLabel",    D_STR,    0),
    FLD("cgType",     D_INT,    0),
    FLD("cgStrings",  D_STRARR, 0),
    FLD("cgImages",   D_IMGARR, 0),
    FLD("cgSelected", "[Z",     0),
    FLD("cgFont",     D_FONT,   0),
    FLD("cgCount",    D_INT,    0),
    FLD("cgIndex",    D_INT,    0),
    FLD("cgFit",      D_INT,    0),
    FLD("EXCLUSIVE",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("MULTIPLE",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("IMPLICIT",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("POPUP",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_DEFAULT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_ON",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_OFF", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method choicegroup_methods[] = {
    M("<init>", "(Ljava/lang/String;I)V", 0),
    M("<init>", "(Ljava/lang/String;I[Ljava/lang/String;[L" NJ_C_IMAGE ";)V", 0),
    M("append", "(Ljava/lang/String;)I", 0),
    M("append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)I", 0),
    M("append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)V", 0),
    M("insert", "(ILjava/lang/String;)V", 0),
    M("insert", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", 0),
    M("set",    "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", 0),
    M("delete",    "(I)V", 0),
    M("deleteAll", "()V", 0),
    M("size",      "()I", 0),
    M("getString", "(I)Ljava/lang/String;", 0),
    M("setString", "(ILjava/lang/String;)V", 0),
    M("getImage",  "(I)L" NJ_C_IMAGE ";", 0),
    M("setImage",  "(IL" NJ_C_IMAGE ";)V", 0),
    M("isSelected", "(I)Z", 0),
    M("setSelectedIndex",  "(I)V", 0),
    M("setSelectedIndex",  "(IZ)V", 0),
    M("getSelectedIndex",  "()I", 0),
    M("setSelectedFlags",  "([Z)V", 0),
    M("getSelectedFlags",  "([Z)I", 0),
    M("setFitPolicy", "(I)V", 0),
    M("getFitPolicy", "()I", 0),
    M("setFont", "(IL" NJ_C_FONT ";)V", 0),
    M("getFont", "(I)L" NJ_C_FONT ";", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

static const nj_builtin_field textfield_fields[] = {
    FLD("tfLabel",       D_STR,   0),
    FLD("tfText",        D_STR,   0),
    FLD("tfChars",       D_CHARR, 0),
    FLD("tfMax",         D_INT,   0),
    FLD("tfConstraints", D_INT,   0),
    FLD("tfCursor",      D_INT,   0),
    FLD("tfSelChar",     D_INT,   0),
    FLD("tfInputMode",   D_INT,   0),
    FLD("tfInputModeName", D_STR, 0),
    FLD("ANY",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("EMAILADDR",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("NUMERIC",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PHONENUMBER", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("URL",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DECIMAL",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PASSWORD",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("UNEDITABLE",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SENSITIVE",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("NON_PREDICTIVE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INITIAL_CAPS_WORD", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INITIAL_CAPS_SENTENCE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
    /* Declared TWICE here until the constant test caught it.  The lookup
     * returns the first match, so the second got its own static slot and was
     * never written - a field that reads 0 and looks fine. */
};

/*
 * javax.microedition.lcdui.Choice: an INTERFACE whose constants a MIDlet reads
 * directly (Choice.IMPLICIT), which is why it has to exist as a class even
 * though nothing implements it here - List and ChoiceGroup are separate
 * builtins with their own copies of the same numbers.
 */
static const nj_builtin_field choice_fields[] = {
    FLD("EXCLUSIVE",        D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("MULTIPLE",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("IMPLICIT",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("POPUP",            D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_DEFAULT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_ON",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_OFF",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method textfield_methods[] = {
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", 0),
    M("getString",       "()Ljava/lang/String;", 0),
    M("setString",       "(Ljava/lang/String;)V", 0),
    M("getChars",        "([C)I", 0),
    M("setChars",        "([CII)V", 0),
    M("insert",          "([CIII)V", 0),
    M("insert",          "(Ljava/lang/String;I)V", 0),
    M("delete",          "(II)V", 0),
    M("size",            "()I", 0),
    M("getMaxSize",      "()I", 0),
    M("setMaxSize",      "(I)I", 0),
    M("getConstraints",  "()I", 0),
    M("setConstraints",  "(I)V", 0),
    M("setInitialInputMode", "(Ljava/lang/String;)V", 0),
    M("getInitialInputMode", "()Ljava/lang/String;", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0),
    M("getCaretPosition", "()I", 0)
};

static const nj_builtin_field datefield_fields[] = {
    FLD("dfLabel",     D_STR, 0),
    FLD("dfTime",      "J",   0),
    FLD("dfZone",      "Ljava/util/TimeZone;", 0),
    FLD("dfMode",      D_INT, 0),
    FLD("dfInputMode", D_INT, 0),
    FLD("DATE",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TIME",      D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DATE_TIME", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method datefield_methods[] = {
    M("<init>", "(Ljava/lang/String;I)V", 0),
    M("<init>", "(Ljava/lang/String;ILjava/util/TimeZone;)V", 0),
    M("getDate",  "()Ljava/util/Date;", 0),
    M("setDate",  "(Ljava/util/Date;)V", 0),
    M("getTimeZone", "()Ljava/util/TimeZone;", 0),
    M("setTimeZone", "(Ljava/util/TimeZone;)V", 0),
    M("setInputMode", "(I)V", 0),
    M("getInputMode", "()I", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

static const nj_builtin_field spacer_fields[] = {
    FLD("spW", D_INT, 0),
    FLD("spH", D_INT, 0)
};

static const nj_builtin_method spacer_methods[] = {
    M("<init>", "(II)V", 0),
    M("setMinimumSize", "(II)V", 0),
    M("njText",   "()Ljava/lang/String;", 0),
    M("njHeight", "(I)I", 0)
};

/* ---- Form / List / TextBox ---- */
static const nj_builtin_method form_methods[] = {
    M("<init>", "(Ljava/lang/String;)V", 0),
    M("<init>", "(Ljava/lang/String;[L" NJ_C_ITEM ";)V", 0),
    M("append", "(Ljava/lang/String;)I", 0),
    M("append", "(L" NJ_C_IMAGE ";)I", 0),
    M("append", "(L" NJ_C_ITEM ";)I", 0),
    M("insert", "(ILjava/lang/String;)V", 0),
    M("insert", "(IL" NJ_C_IMAGE ";)V", 0),
    M("insert", "(IL" NJ_C_ITEM ";)V", 0),
    M("delete",    "(I)V", 0),
    M("deleteAll", "()V", 0),
    M("size",      "()I", 0),
    M("get",       "(I)L" NJ_C_ITEM ";", 0),
    M("set",       "(IL" NJ_C_ITEM ";)V", 0),
    M("setItemStateListener", "(L" NJ_C_ITEMSTATELISTENER ";)V", 0)
};

static const nj_builtin_field list_fields[] = {
    FLD("lsType",    D_INT,    0),
    FLD("lsStrings", D_STRARR, 0),
    FLD("lsImages",  D_IMGARR, 0),
    FLD("lsCount",   D_INT,    0),
    FLD("lsIndex",   D_INT,    0),
    FLD("lsFit",     D_INT,    0),
    FLD("lsFont",    D_FONT,   0),
    FLD("lsSelect",  D_CMD,    0),
    FLD("SELECT_COMMAND", D_CMD, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("EXCLUSIVE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("MULTIPLE",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("IMPLICIT",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_DEFAULT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_ON",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_WRAP_OFF", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method list_methods[] = {
    M("<init>", "(Ljava/lang/String;I)V", 0),
    M("<init>", "(Ljava/lang/String;I[Ljava/lang/String;[L" NJ_C_IMAGE ";)V", 0),
    M("getType", "()I", 0),
    M("append", "(Ljava/lang/String;)I", 0),
    M("append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)I", 0),
    M("insert", "(ILjava/lang/String;)V", 0),
    M("insert", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", 0),
    M("delete",    "(I)V", 0),
    M("deleteAll", "()V", 0),
    M("size",      "()I", 0),
    M("getString", "(I)Ljava/lang/String;", 0),
    M("setString", "(ILjava/lang/String;)V", 0),
    M("getImage",  "(I)L" NJ_C_IMAGE ";", 0),
    M("setImage",  "(IL" NJ_C_IMAGE ";)V", 0),
    M("getSelectedIndex", "()I", 0),
    M("setSelectedIndex", "(I)V", 0),
    M("setSelectedIndex", "(IZ)V", 0),
    M("isSelected",       "(I)Z", 0),
    M("setSelectedFlags", "([Z)V", 0),
    M("getSelectedFlags", "([Z)I", 0),
    M("set",              "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", 0),
    M("setFitPolicy", "(I)V", 0),
    M("getFitPolicy", "()I", 0),
    M("setFont", "(IL" NJ_C_FONT ";)V", 0),
    M("getFont", "(I)L" NJ_C_FONT ";", 0),
    M("setSelectCommand", "(L" NJ_C_COMMAND ";)V", 0),
    M("getSelectCommand", "()L" NJ_C_COMMAND ";", 0)
};

static const nj_builtin_field textbox_fields[] = {
    FLD("tbText",        D_STR,   0),
    FLD("tbChars",       D_CHARR, 0),
    FLD("tbMax",         D_INT,   0),
    FLD("tbConstraints", D_INT,   0),
    FLD("tbCursor",      D_INT,   0),
    FLD("tbSelChar",     D_INT,   0),
    FLD("tbInputMode",   D_INT,   0),
    FLD("tbInputModeName", D_STR, 0),
    FLD("tbBuffer",      D_IMAGE, 0),
    FLD("ANY",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("EMAILADDR",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("NUMERIC",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PHONENUMBER", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("URL",         D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DECIMAL",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("PASSWORD",    D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("UNEDITABLE",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("SENSITIVE",   D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("NON_PREDICTIVE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INITIAL_CAPS_WORD", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("INITIAL_CAPS_SENTENCE", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method textbox_methods[] = {
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", 0),
    M("getString",       "()Ljava/lang/String;", 0),
    M("setString",       "(Ljava/lang/String;)V", 0),
    M("getChars",        "([C)I", 0),
    M("setChars",        "([CII)V", 0),
    M("insert",          "([CIII)V", 0),
    M("insert",          "(Ljava/lang/String;I)V", 0),
    M("delete",          "(II)V", 0),
    M("size",            "()I", 0),
    M("getMaxSize",      "()I", 0),
    M("setMaxSize",      "(I)I", 0),
    M("getConstraints",  "()I", 0),
    M("setConstraints",  "(I)V", 0),
    M("setInitialInputMode", "(Ljava/lang/String;)V", 0),
    M("setTicker",       "(L" NJ_C_TICKER ";)V", 0),
    M("getTicker",       "()L" NJ_C_TICKER ";", 0),
    M("getCaretPosition", "()I", 0)
};

/* ---- Alert / AlertType ---- */
static const nj_builtin_field alert_fields[] = {
    FLD(F_AL_TYPE,    "L" NJ_C_ALERTTYPE ";", 0),
    FLD(F_AL_STRING,  D_STR,   0),
    FLD(F_AL_IMAGE,   D_IMAGE, 0),
    FLD(F_AL_TIMEOUT, D_INT,   0),
    FLD(F_AL_INDEF,   D_BOOL,  0),
    FLD(AL_F_DEADLINE, D_INT,  0),
    FLD("alIndicator", NJ_C_GAUGE, 0),
    FLD("alBuffer",   D_IMAGE, 0),
    FLD("sDefaultTimeout", D_INT, NJ_ACC_STATIC),
    FLD("FOREVER", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("DISMISS_COMMAND", D_CMD, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method alert_methods[] = {
    M("<init>", "(Ljava/lang/String;)V", 0),
    M("<init>", "(Ljava/lang/String;Ljava/lang/String;L" NJ_C_IMAGE ";L" NJ_C_ALERTTYPE ";)V", 0),
    M("getType",   "()L" NJ_C_ALERTTYPE ";", 0),
    M("setType",   "(L" NJ_C_ALERTTYPE ";)V", 0),
    M("getString", "()Ljava/lang/String;", 0),
    M("setString", "(Ljava/lang/String;)V", 0),
    M("getImage",  "()L" NJ_C_IMAGE ";", 0),
    M("setImage",  "(L" NJ_C_IMAGE ";)V", 0),
    M("getTimeout", "()I", 0),
    M("setTimeout", "(I)V", 0),
    M("getDefaultTimeout", "()I", NJ_ACC_STATIC),
    M("setDefaultTimeout", "(I)V", NJ_ACC_STATIC),
    M("setIndicator", "(L" NJ_C_GAUGE ";)V", 0),
    M("getIndicator", "()L" NJ_C_GAUGE ";", 0)
};

static const nj_builtin_field alerttype_fields[] = {
    FLD("atType", D_INT, 0),
    FLD("INFO",         "L" NJ_C_ALERTTYPE ";", NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("WARNING",      "L" NJ_C_ALERTTYPE ";", NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("ERROR",        "L" NJ_C_ALERTTYPE ";", NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("ALARM",        "L" NJ_C_ALERTTYPE ";", NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("CONFIRMATION", "L" NJ_C_ALERTTYPE ";", NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method alerttype_methods[] = {
    M("<init>", "()V", 0),
    M("<init>", "(I)V", 0),
    M("playSound", "(L" NJ_C_DISPLAY ";)Z", 0),
    M("getTypeName", "(L" NJ_C_ALERTTYPE ";)Ljava/lang/String;", NJ_ACC_STATIC),
    M("getTypeName", "()Ljava/lang/String;", 0)
};

/* ---- Display ---- */
static const nj_builtin_field display_fields[] = {
    FLD(F_DISP_CUR,   D_DISPLAY,  0),
    FLD(F_DISP_ALERT, D_DISPLAY,  0),
    FLD("dpQueue",    D_VECTOR,   0),
    FLD("dpImeFocus", D_ITEM, 0),
    FLD("dpImeSession", D_INT, 0),
    FLD("dpImeSequence", D_INT, 0),
    FLD("dpImeConstraints", D_INT, 0),
    FLD("dpImeMax", D_INT, 0),
    FLD("sDisplay",   D_DISPLAYS, NJ_ACC_STATIC),
    FLD("LIST_ELEMENT",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("TEXT_ELEMENT",  D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("IMAGE_ELEMENT", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    /* The six parts of the screen getColor() can be asked about. */
    FLD("COLOR_BACKGROUND",             D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("COLOR_FOREGROUND",             D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("COLOR_HIGHLIGHTED_BACKGROUND", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("COLOR_HIGHLIGHTED_FOREGROUND", D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("COLOR_BORDER",                 D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL),
    FLD("COLOR_HIGHLIGHTED_BORDER",     D_INT, NJ_ACC_STATIC | NJ_ACC_FINAL)
};

static const nj_builtin_method display_methods[] = {
    M("<init>", "()V", 0),
    M("getDisplay", "(Ljavax/microedition/midlet/MIDlet;)L" NJ_C_DISPLAY ";",
      NJ_ACC_STATIC | NJ_ACC_PUBLIC),
    M("setCurrent", "(L" NJ_C_DISPLAYABLE ";)V", 0),
    M("setCurrent", "(L" NJ_C_ALERT ";L" NJ_C_DISPLAYABLE ";)V", 0),
    M("setCurrentItem", "(L" NJ_C_ITEM ";)V", 0),
    M("getCurrent", "()L" NJ_C_DISPLAYABLE ";", 0),
    M("callSerially", "(Ljava/lang/Runnable;)V", 0),
    /* static (MIDP) and instance (the compile stubs) spellings of the same
     * device queries; the VM resolves whichever form the caller emitted. */
    M("isColor",     "()Z", NJ_ACC_STATIC),
    M("isColor",     "()Z", 0),
    M("numColors",   "()I", NJ_ACC_STATIC),
    M("numColors",   "()I", 0),
    M("numAlphaLevels", "()I", NJ_ACC_STATIC),
    M("numAlphaLevels", "()I", 0),
    M("flashBacklight", "(I)Z", NJ_ACC_STATIC),
    M("flashBacklight", "(I)V", 0),
    M("vibrate",     "(I)Z", NJ_ACC_STATIC),
    M("vibrate",     "(I)Z", 0),
    M("getBestImageWidth",  "(I)I", 0),
    M("getBestImageHeight", "(I)I", 0),
    /* MIDP 2.0 colour queries.  getColor is also declared in the boolean shape
     * some stubs emit, so the VM resolves whichever form the caller wrote. */
    M("getColor",       "(I)I", 0),
    M("getColor",       "(I)Z", 0),
    M("getBorderStyle", "(Z)I", 0)
};

/* ---- Screen: the abstract parent of the "content" Displayables ---- */
/*
 * The item storage lives on Screen rather than on Form, because Form, List and
 * TextBox all need it and List is NOT a Form in MIDP.  Declaring it here means
 * one field object, one offset, and a Form-relative lookup that finds the same
 * slot for every kind of screen.
 */
static const nj_builtin_field screen_fields[] = {
    FLD("fmItems",   D_ITEMARR, 0),
    FLD("fmCount",   D_INT,     0),
    FLD("fmIndex",   D_INT,     0),
    FLD("fmScroll",  D_INT,     0),
    FLD("fmItemListener", D_ISL, 0),
    FLD("fmBuffer",  D_IMAGE,   0)
};

static const nj_builtin_method screen_methods[] = {
    M("<init>", "()V", 0)
};

NJFN(screen_init)
{
    return d_init(vm, th, args, ret);
}

/* ---- interfaces: declared abstract, no natives ---- */
static const nj_builtin_method commandlistener_methods[] = {
    M("commandAction",
      "(L" NJ_C_COMMAND ";L" NJ_C_DISPLAYABLE ";)V",
      NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT)
};

static const nj_builtin_method itemcommandlistener_methods[] = {
    M("commandAction", "(L" NJ_C_COMMAND ";L" NJ_C_ITEM ";)V",
      NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT)
};

static const nj_builtin_method itemstatelistener_methods[] = {
    M("itemStateChanged", "(L" NJ_C_ITEM ";)V",
      NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT)
};

#define NJ_LCDUI_N(a) (nj_u2)(sizeof(a) / sizeof((a)[0]))

const nj_builtin_class nj_lib_lcdui_classes[] = {
    { "javax/microedition/lcdui/Choice", NULL,
      NJ_ACC_PUBLIC | NJ_ACC_INTERFACE | NJ_ACC_ABSTRACT,
      choice_fields,
      (nj_u2)(sizeof(choice_fields) / sizeof(choice_fields[0])),
      NULL, 0u },
    { NJ_C_DISPLAYABLE, "java/lang/Object", NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT,
      displayable_fields, NJ_LCDUI_N(displayable_fields),
      displayable_methods, NJ_LCDUI_N(displayable_methods) },
    { "javax/microedition/lcdui/Screen", NJ_C_DISPLAYABLE,
      NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT,
      screen_fields, NJ_LCDUI_N(screen_fields),
      screen_methods, NJ_LCDUI_N(screen_methods) },
    { NJ_C_CANVAS, NJ_C_DISPLAYABLE, NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT,
      canvas_fields, NJ_LCDUI_N(canvas_fields),
      canvas_methods, NJ_LCDUI_N(canvas_methods) },
    { NJ_C_GRAPHICS, "java/lang/Object", NJ_ACC_PUBLIC,
      graphics_fields, NJ_LCDUI_N(graphics_fields),
      graphics_methods, NJ_LCDUI_N(graphics_methods) },
    { NJ_C_IMAGE, "java/lang/Object", NJ_ACC_PUBLIC,
      image_fields, NJ_LCDUI_N(image_fields),
      image_methods, NJ_LCDUI_N(image_methods) },
    { NJ_C_FONT, "java/lang/Object", NJ_ACC_PUBLIC | NJ_ACC_FINAL,
      font_fields, NJ_LCDUI_N(font_fields),
      font_methods, NJ_LCDUI_N(font_methods) },
    { NJ_C_COMMAND, "java/lang/Object", NJ_ACC_PUBLIC,
      command_fields, NJ_LCDUI_N(command_fields),
      command_methods, NJ_LCDUI_N(command_methods) },
    { NJ_C_TICKER, "java/lang/Object", NJ_ACC_PUBLIC,
      ticker_fields, NJ_LCDUI_N(ticker_fields),
      ticker_methods, NJ_LCDUI_N(ticker_methods) },
    { NJ_C_ALERT, "javax/microedition/lcdui/Screen", NJ_ACC_PUBLIC,
      alert_fields, NJ_LCDUI_N(alert_fields),
      alert_methods, NJ_LCDUI_N(alert_methods) },
    { NJ_C_ALERTTYPE, "java/lang/Object", NJ_ACC_PUBLIC,
      alerttype_fields, NJ_LCDUI_N(alerttype_fields),
      alerttype_methods, NJ_LCDUI_N(alerttype_methods) },
    { NJ_C_FORM, "javax/microedition/lcdui/Screen", NJ_ACC_PUBLIC,
      NULL, 0u, form_methods, NJ_LCDUI_N(form_methods) },
    { NJ_C_LIST, "javax/microedition/lcdui/Screen", NJ_ACC_PUBLIC,
      list_fields, NJ_LCDUI_N(list_fields),
      list_methods, NJ_LCDUI_N(list_methods) },
    { NJ_C_TEXTBOX, "javax/microedition/lcdui/Screen", NJ_ACC_PUBLIC,
      textbox_fields, NJ_LCDUI_N(textbox_fields),
      textbox_methods, NJ_LCDUI_N(textbox_methods) },
    { NJ_C_ITEM, "java/lang/Object", NJ_ACC_PUBLIC | NJ_ACC_ABSTRACT,
      item_fields, NJ_LCDUI_N(item_fields),
      item_methods, NJ_LCDUI_N(item_methods) },
    { NJ_C_CUSTOMITEM, NJ_C_ITEM, NJ_ACC_PUBLIC,
      customitem_fields, NJ_LCDUI_N(customitem_fields),
      customitem_methods, NJ_LCDUI_N(customitem_methods) },
    { NJ_C_STRINGITEM, NJ_C_ITEM, NJ_ACC_PUBLIC,
      stringitem_fields, NJ_LCDUI_N(stringitem_fields),
      stringitem_methods, NJ_LCDUI_N(stringitem_methods) },
    { NJ_C_IMAGEITEM, NJ_C_ITEM, NJ_ACC_PUBLIC,
      imageitem_fields, NJ_LCDUI_N(imageitem_fields),
      imageitem_methods, NJ_LCDUI_N(imageitem_methods) },
    { NJ_C_GAUGE, NJ_C_ITEM, NJ_ACC_PUBLIC,
      gauge_fields, NJ_LCDUI_N(gauge_fields),
      gauge_methods, NJ_LCDUI_N(gauge_methods) },
    { NJ_C_CHOICEGROUP, NJ_C_ITEM, NJ_ACC_PUBLIC,
      choicegroup_fields, NJ_LCDUI_N(choicegroup_fields),
      choicegroup_methods, NJ_LCDUI_N(choicegroup_methods) },
    { NJ_C_TEXTFIELD, NJ_C_ITEM, NJ_ACC_PUBLIC,
      textfield_fields, NJ_LCDUI_N(textfield_fields),
      textfield_methods, NJ_LCDUI_N(textfield_methods) },
    { NJ_C_DATEFIELD, NJ_C_ITEM, NJ_ACC_PUBLIC,
      datefield_fields, NJ_LCDUI_N(datefield_fields),
      datefield_methods, NJ_LCDUI_N(datefield_methods) },
    { NJ_C_SPACER, NJ_C_ITEM, NJ_ACC_PUBLIC,
      spacer_fields, NJ_LCDUI_N(spacer_fields),
      spacer_methods, NJ_LCDUI_N(spacer_methods) },
    { NJ_C_DISPLAY, "java/lang/Object", NJ_ACC_PUBLIC | NJ_ACC_FINAL,
      display_fields, NJ_LCDUI_N(display_fields),
      display_methods, NJ_LCDUI_N(display_methods) },
    { NJ_C_COMMANDLISTENER, NULL, NJ_ACC_PUBLIC | NJ_ACC_INTERFACE | NJ_ACC_ABSTRACT,
      NULL, 0u, commandlistener_methods, NJ_LCDUI_N(commandlistener_methods) },
    { NJ_C_ITEMCOMMANDLISTENER, NULL, NJ_ACC_PUBLIC | NJ_ACC_INTERFACE | NJ_ACC_ABSTRACT,
      NULL, 0u, itemcommandlistener_methods, NJ_LCDUI_N(itemcommandlistener_methods) },
    { NJ_C_ITEMSTATELISTENER, NULL, NJ_ACC_PUBLIC | NJ_ACC_INTERFACE | NJ_ACC_ABSTRACT,
      NULL, 0u, itemstatelistener_methods, NJ_LCDUI_N(itemstatelistener_methods) }
};
const int nj_lib_lcdui_class_count =
    (int)(sizeof(nj_lib_lcdui_classes) / sizeof(nj_lib_lcdui_classes[0]));

const nj_native_entry nj_lib_lcdui_table[] = {
    { "javax/microedition/lcdui/Screen", "<init>", "()V", screen_init },
    { NJ_C_IMAGE, "<init>", "()V", no_public_constructor },
    { NJ_C_IMAGE, "createImage", "(II)L" NJ_C_IMAGE ";", img_createImage_wh },
    { NJ_C_IMAGE, "createImage", "(L" NJ_C_IMAGE ";)L" NJ_C_IMAGE ";", img_createImage_copy },
    { NJ_C_IMAGE, "createImage", "(IIIIII)L" NJ_C_IMAGE ";", img_createImage_sixints },
    { NJ_C_IMAGE, "createImage", "(L" NJ_C_IMAGE ";IIIII)L" NJ_C_IMAGE ";", img_createImage_img },
    { NJ_C_IMAGE, "createImage", "([BII)L" NJ_C_IMAGE ";", img_createImage_bytes3 },
    { NJ_C_IMAGE, "createImage", "(Ljava/io/InputStream;)L" NJ_C_IMAGE ";", img_createImage_stream },
    { NJ_C_IMAGE, "createImage", "([BIII)L" NJ_C_IMAGE ";", img_createImage_bytes },
    { NJ_C_IMAGE, "createImage", "(Ljava/lang/String;)L" NJ_C_IMAGE ";", img_createImage_name },
    { NJ_C_IMAGE, "createRGBImage", "([IIIZ)L" NJ_C_IMAGE ";", img_createRGBImage },
    { NJ_C_IMAGE, "getWidth", "()I", img_getWidth },
    { NJ_C_IMAGE, "getHeight", "()I", img_getHeight },
    { NJ_C_IMAGE, "isMutable", "()Z", img_isMutable },
    { NJ_C_IMAGE, "getGraphics", "()L" NJ_C_GRAPHICS ";", img_getGraphics },
    { NJ_C_IMAGE, "getRGB", "([IIIIIII)V", img_getRGB },

    { NJ_C_FONT, "<init>", "()V", no_public_constructor },
    { NJ_C_FONT, "getFont", "(I)L" NJ_C_FONT ";", font_getFontStatic1 },
    { NJ_C_FONT, "getFont", "(III)L" NJ_C_FONT ";", font_getFontStatic3 },
    { NJ_C_FONT, "getDefaultFont", "()L" NJ_C_FONT ";", font_getDefaultFont },
    { NJ_C_FONT, "getFace", "()I", font_getFace },
    { NJ_C_FONT, "getStyle", "()I", font_getStyle },
    { NJ_C_FONT, "getSize", "()I", font_getSize },
    { NJ_C_FONT, "isPlain", "()Z", font_isPlain },
    { NJ_C_FONT, "isBold", "()Z", font_isBold },
    { NJ_C_FONT, "isItalic", "()Z", font_isItalic },
    { NJ_C_FONT, "isUnderlined", "()Z", font_isUnderlined },
    { NJ_C_FONT, "getHeight", "()I", font_getHeight },
    { NJ_C_FONT, "getBaselinePosition", "()I", font_getBaselinePosition },
    { NJ_C_FONT, "getAscent", "()I", font_getAscent },
    { NJ_C_FONT, "getDescent", "()I", font_getDescent },
    { NJ_C_FONT, "charWidth", "(C)I", font_charWidth },
    { NJ_C_FONT, "charsWidth", "([CII)I", font_charsWidth },
    { NJ_C_FONT, "stringWidth", "(Ljava/lang/String;)I", font_stringWidth },
    { NJ_C_FONT, "substringWidth", "(Ljava/lang/String;II)I", font_substringWidth },

    { NJ_C_GRAPHICS, "<init>", "(L" NJ_C_IMAGE ";)V", g_init },
    { NJ_C_GRAPHICS, "<init>", "()V", g_init_noarg },
    { NJ_C_GRAPHICS, "translate", "(II)V", g_translate },
    { NJ_C_GRAPHICS, "getTranslateX", "()I", g_getTranslateX },
    { NJ_C_GRAPHICS, "getTranslateY", "()I", g_getTranslateY },
    { NJ_C_GRAPHICS, "setClip", "(IIII)V", g_setClip },
    { NJ_C_GRAPHICS, "clipRect", "(IIII)V", g_clipRect },
    { NJ_C_GRAPHICS, "getClipX", "()I", g_getClipX },
    { NJ_C_GRAPHICS, "getClipY", "()I", g_getClipY },
    { NJ_C_GRAPHICS, "getClipWidth", "()I", g_getClipWidth },
    { NJ_C_GRAPHICS, "getClipHeight", "()I", g_getClipHeight },
    { NJ_C_GRAPHICS, "setColor", "(I)V", g_setColor },
    { NJ_C_GRAPHICS, "setColor", "(III)V", g_setColorRGB },
    { NJ_C_GRAPHICS, "getColor", "()I", g_getColor },
    { NJ_C_GRAPHICS, "getDisplayColor", "(I)I", g_getDisplayColor },
    { NJ_C_GRAPHICS, "getRedComponent", "()I", g_getRedComponent },
    { NJ_C_GRAPHICS, "getGreenComponent", "()I", g_getGreenComponent },
    { NJ_C_GRAPHICS, "getBlueComponent", "()I", g_getBlueComponent },
    { NJ_C_GRAPHICS, "getAlphaComponent", "()I", g_getAlphaComponent },
    { NJ_C_GRAPHICS, "setAlpha", "(I)V", g_setAlpha },
    { NJ_C_GRAPHICS, "getAlpha", "()I", g_getAlpha },
    { NJ_C_GRAPHICS, "getGrayScale", "()I", g_getGrayScale },
    { NJ_C_GRAPHICS, "setGrayScale", "(I)V", g_setGrayScale },
    { NJ_C_GRAPHICS, "setBlendMode", "(I)V", g_setBlendMode },
    { NJ_C_GRAPHICS, "getBlendMode", "()I", g_getBlendMode },
    { NJ_C_GRAPHICS, "setStrokeStyle", "(I)V", g_setStrokeStyle },
    { NJ_C_GRAPHICS, "getStrokeStyle", "()I", g_getStrokeStyle },
    { NJ_C_GRAPHICS, "setFont", "(L" NJ_C_FONT ";)V", g_setFont },
    { NJ_C_GRAPHICS, "getFont", "()L" NJ_C_FONT ";", g_getFont },
    { NJ_C_GRAPHICS, "setXORMode", "(Z)V", g_setXORModeFlag },
    { NJ_C_GRAPHICS, "setXORMode", "(L" NJ_C_GRAPHICS ";)V", g_setXORMode },
    { NJ_C_GRAPHICS, "drawLine", "(IIII)V", g_drawLine },
    { NJ_C_GRAPHICS, "drawRect", "(IIII)V", g_drawRect },
    { NJ_C_GRAPHICS, "fillRect", "(IIII)V", g_fillRect },
    { NJ_C_GRAPHICS, "setARGBColor",         "(I)V",   dg_setARGBColor },
    { NJ_C_GRAPHICS, "getNativePixelFormat", "()I",    dg_getNativePixelFormat },
    { NJ_C_GRAPHICS, "drawImage", "(L" NJ_C_IMAGE ";IIII)V", dg_drawImage },
    { NJ_C_GRAPHICS, "fillTriangle", "(IIIIIII)V", dg_fillTriangle },
    { NJ_C_GRAPHICS, "drawTriangle", "(IIIIIII)V", dg_drawTriangle },
    { NJ_C_GRAPHICS, "drawPolygon", "([II[IIII)V", dg_drawPolygon },
    { NJ_C_GRAPHICS, "fillPolygon", "([II[IIII)V", dg_fillPolygon },
    { NJ_C_GRAPHICS, "drawPixels",  "([SZIIIIIIII)V", dg_drawPixels },
    { NJ_C_GRAPHICS, "getPixels",   "([SIIIIIII)V",   dg_getPixels },
    { NJ_C_GRAPHICS, "getPixels",   "([IIIIIIII)V",   dg_getPixelsInt },
    { NJ_C_GRAPHICS, "drawPixels",  "([IZIIIIIIII)V", dg_drawPixelsInt },
    { NJ_C_GRAPHICS, "drawPixels",  "([B[BIIIIIIII)V", dg_drawPixelsBytes },
    { NJ_C_GRAPHICS, "getPixels",   "([B[BIIIIIII)V",  dg_getPixelsBytes },
    { NJ_C_GRAPHICS, "getAlphaComponent", "()I",       dg_getAlphaComponent },
    { NJ_C_GRAPHICS, "drawRoundRect", "(IIIIII)V", g_drawRoundRect },
    { NJ_C_GRAPHICS, "fillRoundRect", "(IIIIII)V", g_fillRoundRect },
    { NJ_C_GRAPHICS, "drawArc", "(IIIIII)V", g_drawArc },
    { NJ_C_GRAPHICS, "fillArc", "(IIIIII)V", g_fillArc },
    { NJ_C_GRAPHICS, "drawTriangle", "(IIIIII)V", g_drawTriangle },
    { NJ_C_GRAPHICS, "fillTriangle", "(IIIIII)V", g_fillTriangle },
    { NJ_C_GRAPHICS, "drawString", "(Ljava/lang/String;III)V", g_drawString },
    { NJ_C_GRAPHICS, "drawString", "(Ljava/lang/String;II)V", g_drawString3 },
    { NJ_C_GRAPHICS, "drawSubstring", "(Ljava/lang/String;IIIII)V", g_drawSubstring },
    { NJ_C_GRAPHICS, "drawChars", "([CIIIII)V", g_drawChars },
    { NJ_C_GRAPHICS, "drawChar", "(CIII)V", g_drawChar },
    { NJ_C_GRAPHICS, "drawImage", "(L" NJ_C_IMAGE ";III)V", g_drawImage },
    { NJ_C_GRAPHICS, "drawRegion", "(L" NJ_C_IMAGE ";IIIIIIII)V", g_drawRegion },
    { NJ_C_GRAPHICS, "drawRegion", "(L" NJ_C_IMAGE ";IIIIIIIII)V", g_drawRegion },
    { NJ_C_GRAPHICS, "drawRGB", "([IIIIIIIZ)V", g_drawRGB },
    { NJ_C_GRAPHICS, "copyArea", "(IIIIIII)V", g_copyArea },

    { NJ_C_DISPLAYABLE, "<init>", "()V", d_init },
    { NJ_C_DISPLAYABLE, "getWidth", "()I", d_getWidth },
    { NJ_C_DISPLAYABLE, "getHeight", "()I", d_getHeight },
    { NJ_C_DISPLAYABLE, "getTitle", "()Ljava/lang/String;", d_getTitle },
    { NJ_C_DISPLAYABLE, "setTitle", "(Ljava/lang/String;)V", d_setTitle },
    { NJ_C_DISPLAYABLE, "getTicker", "()L" NJ_C_TICKER ";", d_getTicker },
    { NJ_C_DISPLAYABLE, "setTicker", "(L" NJ_C_TICKER ";)V", d_setTicker },
    { NJ_C_DISPLAYABLE, "addCommand", "(L" NJ_C_COMMAND ";)V", d_addCommand },
    { NJ_C_DISPLAYABLE, "removeCommand", "(L" NJ_C_COMMAND ";)V", d_removeCommand },
    { NJ_C_DISPLAYABLE, "setCommandListener", "(L" NJ_C_COMMANDLISTENER ";)V", d_setCommandListener },
    { NJ_C_DISPLAYABLE, "getCommandListener", "()L" NJ_C_COMMANDLISTENER ";", d_getCommandListener },
    { NJ_C_DISPLAYABLE, "isShown", "()Z", d_isShown },
    { NJ_C_DISPLAYABLE, "sizeChanged", "(II)V", d_sizeChanged },
    { NJ_C_DISPLAYABLE, "getKeyName", "(I)Ljava/lang/String;", d_getKeyName },
    { NJ_C_DISPLAYABLE, "getKeyChar", "()I", d_getKeyChar },
    { NJ_C_DISPLAYABLE, "setFullScreenMode", "(Z)V", d_setFullScreenMode },
    { NJ_C_DISPLAYABLE, "isFullScreenMode", "()Z", d_isFullScreenMode },

    { NJ_C_CANVAS, "<init>", "()V", c_init },
    { NJ_C_CANVAS, "showNotify", "()V", c_visibility_notify },
    { NJ_C_CANVAS, "hideNotify", "()V", c_visibility_notify },
    { NJ_C_CANVAS, "drawNotify", "()V", c_visibility_notify },
    { NJ_C_CANVAS, "keyPressed",      "(I)V",  canvas_noop_i },
    { NJ_C_CANVAS, "keyReleased",     "(I)V",  canvas_noop_i },
    { NJ_C_CANVAS, "keyRepeated",     "(I)V",  canvas_noop_i },
    { NJ_C_CANVAS, "pointerPressed",  "(II)V", canvas_noop_ii },
    { NJ_C_CANVAS, "pointerReleased", "(II)V", canvas_noop_ii },
    { NJ_C_CANVAS, "pointerDragged",  "(II)V", canvas_noop_ii },
    { NJ_C_CANVAS, "getWidth", "()I", c_getWidth },
    { NJ_C_CANVAS, "getHeight", "()I", c_getHeight },
    { NJ_C_CANVAS, "isDoubleBuffered", "()Z", c_isDoubleBuffered },
    { NJ_C_CANVAS, "hasPointerEvents", "()Z", c_hasPointerEvents },
    { NJ_C_CANVAS, "hasPointerMotionEvents", "()Z", c_hasPointerMotionEvents },
    { NJ_C_CANVAS, "hasRepeatEvents", "()Z", c_hasRepeatEvents },
    { NJ_C_CANVAS, "getGameAction", "(I)I", c_getGameAction },
    { NJ_C_CANVAS, "getKeyCode", "(I)I", c_getKeyCode },
    { NJ_C_CANVAS, "getKeyName", "(I)Ljava/lang/String;", c_getKeyName },
    { NJ_C_CANVAS, "repaint", "()V", c_repaint_all },
    { NJ_C_CANVAS, "repaint", "(IIII)V", c_repaint },
    { NJ_C_CANVAS, "serviceRepaints", "()V", c_serviceRepaints },
    { NJ_C_CANVAS, "setFullScreenMode", "(Z)V", c_setFullScreenMode },

    { NJ_C_COMMAND, "<init>", "(Ljava/lang/String;II)V", cmd_init },
    { NJ_C_COMMAND, "<init>", "(Ljava/lang/String;III)V", cmd_init_long },
    { NJ_C_COMMAND, "getCommandType", "()I", cmd_getCommandType },
    { NJ_C_COMMAND, "getLabel", "()Ljava/lang/String;", cmd_getLabel },
    { NJ_C_COMMAND, "getLongLabel", "()Ljava/lang/String;", cmd_getLongLabel },
    { NJ_C_COMMAND, "getPriority", "()I", cmd_getPriority },
    { NJ_C_COMMAND, "compareTo", "(L" NJ_C_COMMAND ";)I", cmd_compareTo },
    { NJ_C_COMMAND, "<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", cmd_init_labels },

    { NJ_C_TICKER, "<init>", "(Ljava/lang/String;)V", ticker_init },
    { NJ_C_TICKER, "getString", "()Ljava/lang/String;", ticker_getString },
    { NJ_C_TICKER, "setString", "(Ljava/lang/String;)V", ticker_setString },

    { NJ_C_ITEM, "<init>", "()V", item_init },
    { NJ_C_ITEM, "getLabel", "()Ljava/lang/String;", item_getLabel },
    { NJ_C_ITEM, "setLabel", "(Ljava/lang/String;)V", item_setLabel },
    { NJ_C_ITEM, "getLayout", "()I", item_getLayout },
    { NJ_C_ITEM, "setLayout", "(I)V", item_setLayout },
    { NJ_C_ITEM, "addCommand", "(L" NJ_C_COMMAND ";)V", item_addCommand },
    { NJ_C_ITEM, "removeCommand", "(L" NJ_C_COMMAND ";)V", item_removeCommand },
    { NJ_C_ITEM, "setItemCommandListener", "(L" NJ_C_ITEMCOMMANDLISTENER ";)V", item_setItemCommandListener },
    { NJ_C_ITEM, "getItemCommandListener", "()L" NJ_C_ITEMCOMMANDLISTENER ";", item_getItemCommandListener },
    { NJ_C_ITEM, "setPreferredSize", "(II)V", item_setPreferredSize },
    { NJ_C_ITEM, "getMinimumWidth", "()I", item_getMinimumWidth },
    { NJ_C_ITEM, "getMinimumHeight", "()I", item_getMinimumHeight },
    { NJ_C_ITEM, "getPreferredWidth", "()I", item_getPreferredWidth },
    { NJ_C_ITEM, "getPreferredHeight", "()I", item_getPreferredHeight },
    { NJ_C_ITEM, "notifyStateChanged", "()V", item_notifyStateChanged },
    { NJ_C_ITEM, "setDefaultCommand", "(L" NJ_C_COMMAND ";)V", item_setDefaultCommand },
    { NJ_C_ITEM, "getDefaultCommand", "()L" NJ_C_COMMAND ";", item_getDefaultCommand },
    { NJ_C_ITEM, "njText", "()Ljava/lang/String;", item_njText },
    { NJ_C_ITEM, "njHeight", "(I)I", item_njHeight },
    { NJ_C_ITEM, "njSelected", "(I)Ljava/lang/String;", item_njSelected },
    { NJ_C_CUSTOMITEM, "<init>", "(Ljava/lang/String;)V", ci_init },
    { NJ_C_CUSTOMITEM, "paint", "(L" NJ_C_GRAPHICS ";II)V", ci_paint },
    { NJ_C_CUSTOMITEM, "getPrefContentWidth",  "(I)I", ci_getPrefContentWidth },
    { NJ_C_CUSTOMITEM, "getPrefContentHeight", "(I)I", ci_getPrefContentHeight },
    { NJ_C_CUSTOMITEM, "getMinContentWidth",   "()I", ci_getMinContentWidth },
    { NJ_C_CUSTOMITEM, "getMinContentHeight",  "()I", ci_getMinContentHeight },
    { NJ_C_CUSTOMITEM, "getContentWidth",      "()I", ci_getContentWidth },
    { NJ_C_CUSTOMITEM, "getContentHeight",     "()I", ci_getContentHeight },
    { NJ_C_CUSTOMITEM, "sizeChanged", "(II)V", ci_sizeChanged },
    { NJ_C_CUSTOMITEM, "repaint",     "()V", ci_repaint },
    { NJ_C_CUSTOMITEM, "invalidate",  "()V", ci_invalidate },
    { NJ_C_CUSTOMITEM, "setPreferredSize", "(II)V", ci_setPreferredSize },
    { NJ_C_CUSTOMITEM, "getInteractionModes", "()I", ci_getInteractionModes },
    { NJ_C_CUSTOMITEM, "traverse", "(III[I)Z", ci_traverse },
    { NJ_C_CUSTOMITEM, "traverseOut", "()V", ci_traverseOut },
    { NJ_C_CUSTOMITEM, "getGameAction", "(I)I", ci_getGameAction },
    { NJ_C_CUSTOMITEM, "isFocusable", "()Z", ci_isFocusable },
    { NJ_C_CUSTOMITEM, "keyPressed",  "(I)V", ci_keyPressed },
    { NJ_C_CUSTOMITEM, "keyReleased", "(I)V", ci_keyReleased },
    { NJ_C_CUSTOMITEM, "keyRepeated", "(I)V", ci_keyRepeated },
    { NJ_C_CUSTOMITEM, "pointerPressed",  "(II)V", ci_pointerPressed },
    { NJ_C_CUSTOMITEM, "pointerReleased", "(II)V", ci_pointerReleased },
    { NJ_C_CUSTOMITEM, "pointerDragged",  "(II)V", ci_pointerDragged },
    { NJ_C_CUSTOMITEM, "njText",   "()Ljava/lang/String;", ci_njText },
    { NJ_C_CUSTOMITEM, "njHeight", "(I)I", ci_njHeight },
    { NJ_C_CUSTOMITEM, "njDraw", "(L" NJ_C_GRAPHICS ";IIIZ)I", ci_njDraw },

    { NJ_C_STRINGITEM, "<init>", "(Ljava/lang/String;Ljava/lang/String;)V", si_init },
    { NJ_C_STRINGITEM, "<init>", "(Ljava/lang/String;Ljava/lang/String;I)V", si_init_mode },
    { NJ_C_STRINGITEM, "getFont", "()L" NJ_C_FONT ";", si_getFont },
    { NJ_C_STRINGITEM, "setFont", "(L" NJ_C_FONT ";)V", si_setFont },
    { NJ_C_STRINGITEM, "getText", "()Ljava/lang/String;", si_getText },
    { NJ_C_STRINGITEM, "setText", "(Ljava/lang/String;)V", si_setText },
    { NJ_C_STRINGITEM, "getAppearanceMode", "()I", si_getAppearanceMode },
    { NJ_C_STRINGITEM, "addCommand", "(L" NJ_C_COMMAND ";)V", si_addCommand },
    { NJ_C_STRINGITEM, "removeCommand", "(L" NJ_C_COMMAND ";)V", si_removeCommand },
    { NJ_C_STRINGITEM, "setItemCommandListener", "(L" NJ_C_ITEMCOMMANDLISTENER ";)V", si_setItemCommandListener },
    { NJ_C_STRINGITEM, "getItemCommandListener", "()L" NJ_C_ITEMCOMMANDLISTENER ";", item_getItemCommandListener },
    { NJ_C_STRINGITEM, "njText", "()Ljava/lang/String;", si_njText },
    { NJ_C_STRINGITEM, "njHeight", "(I)I", si_njHeight },

    { NJ_C_IMAGEITEM, "<init>", "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;)V", ii_init },
    { NJ_C_IMAGEITEM, "getImage", "()L" NJ_C_IMAGE ";", ii_getImage },
    { NJ_C_IMAGEITEM, "setImage", "(L" NJ_C_IMAGE ";)V", ii_setImage },
    { NJ_C_IMAGEITEM, "getAltText", "()Ljava/lang/String;", ii_getAltText },
    { NJ_C_IMAGEITEM, "setAltText", "(Ljava/lang/String;)V", ii_setAltText },
    { NJ_C_IMAGEITEM, "setLayout", "(I)V", ii_setLayout },
    { NJ_C_IMAGEITEM, "getAppearanceMode", "()I", ii_getAppearanceMode },
    { NJ_C_IMAGEITEM, "njText", "()Ljava/lang/String;", ii_njText },
    { NJ_C_IMAGEITEM, "njHeight", "(I)I", ii_njHeight },
    { NJ_C_IMAGEITEM, "<init>", "(Ljava/lang/String;L" NJ_C_IMAGE ";ILjava/lang/String;I)V", ii_init_app },

    { NJ_C_GAUGE, "<init>", "(Ljava/lang/String;ZII)V", gauge_init },
    { NJ_C_GAUGE, "setValue", "(I)V", gauge_setValue },
    { NJ_C_GAUGE, "getValue", "()I", gauge_getValue },
    { NJ_C_GAUGE, "setMaxValue", "(I)V", gauge_setMaxValue },
    { NJ_C_GAUGE, "getMaxValue", "()I", gauge_getMaxValue },
    { NJ_C_GAUGE, "isInteractive", "()Z", gauge_isInteractive },
    { NJ_C_GAUGE, "njText", "()Ljava/lang/String;", gauge_njText },
    { NJ_C_GAUGE, "njHeight", "(I)I", gauge_njHeight },

    { NJ_C_CHOICEGROUP, "<init>", "(Ljava/lang/String;I)V", cg_init },
    { NJ_C_CHOICEGROUP, "<init>", "(Ljava/lang/String;I[Ljava/lang/String;[L" NJ_C_IMAGE ";)V", cg_init_arrays },
    { NJ_C_CHOICEGROUP, "set", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", cg_set },
    { NJ_C_CHOICEGROUP, "setSelectedIndex", "(IZ)V", cg_setSelectedIndex2 },
    { NJ_C_CHOICEGROUP, "append", "(Ljava/lang/String;)I", cg_append },
    { NJ_C_CHOICEGROUP, "append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)I", cg_append_img },
    { NJ_C_CHOICEGROUP, "append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)V", cg_append_img },
    { NJ_C_CHOICEGROUP, "insert", "(ILjava/lang/String;)V", cg_insert },
    { NJ_C_CHOICEGROUP, "insert", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", cg_insert_img },
    { NJ_C_CHOICEGROUP, "delete", "(I)V", cg_delete },
    { NJ_C_CHOICEGROUP, "deleteAll", "()V", cg_deleteAll },
    { NJ_C_CHOICEGROUP, "size", "()I", cg_size },
    { NJ_C_CHOICEGROUP, "getString", "(I)Ljava/lang/String;", cg_getString },
    { NJ_C_CHOICEGROUP, "setString", "(ILjava/lang/String;)V", cg_setString },
    { NJ_C_CHOICEGROUP, "getImage", "(I)L" NJ_C_IMAGE ";", cg_getImage },
    { NJ_C_CHOICEGROUP, "setImage", "(IL" NJ_C_IMAGE ";)V", cg_setImage },
    { NJ_C_CHOICEGROUP, "isSelected", "(I)Z", cg_isSelected },
    { NJ_C_CHOICEGROUP, "setSelectedIndex", "(I)V", cg_setSelectedIndex },
    { NJ_C_CHOICEGROUP, "getSelectedIndex", "()I", cg_getSelectedIndex },
    { NJ_C_CHOICEGROUP, "setSelectedFlags", "([Z)V", cg_setSelectedFlags },
    { NJ_C_CHOICEGROUP, "getSelectedFlags", "([Z)I", cg_getSelectedFlags },
    { NJ_C_CHOICEGROUP, "setFitPolicy", "(I)V", cg_setFitPolicy },
    { NJ_C_CHOICEGROUP, "getFitPolicy", "()I", cg_getFitPolicy },
    { NJ_C_CHOICEGROUP, "setFont", "(IL" NJ_C_FONT ";)V", cg_setFont },
    { NJ_C_CHOICEGROUP, "getFont", "(I)L" NJ_C_FONT ";", cg_getFont },
    { NJ_C_CHOICEGROUP, "njText", "()Ljava/lang/String;", cg_njText },
    { NJ_C_CHOICEGROUP, "njHeight", "(I)I", cg_njHeight },

    { NJ_C_TEXTFIELD, "<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", tf_init },
    { NJ_C_TEXTFIELD, "getString", "()Ljava/lang/String;", tf_getString },
    { NJ_C_TEXTFIELD, "setString", "(Ljava/lang/String;)V", tf_setString },
    { NJ_C_TEXTFIELD, "getChars", "([C)I", tf_getChars },
    { NJ_C_TEXTFIELD, "insert", "(Ljava/lang/String;I)V", tf_insert_str },
    { NJ_C_TEXTFIELD, "setChars", "([CII)V", tf_setChars },
    { NJ_C_TEXTFIELD, "insert", "([CIII)V", tf_insert },
    { NJ_C_TEXTFIELD, "delete", "(II)V", tf_delete },
    { NJ_C_TEXTFIELD, "size", "()I", tf_size },
    { NJ_C_TEXTFIELD, "getMaxSize", "()I", tf_getMaxSize },
    { NJ_C_TEXTFIELD, "setMaxSize", "(I)I", tf_setMaxSize },
    { NJ_C_TEXTFIELD, "getConstraints", "()I", tf_getConstraints },
    { NJ_C_TEXTFIELD, "setConstraints", "(I)V", tf_setConstraints },
    { NJ_C_TEXTFIELD, "setInitialInputMode", "(Ljava/lang/String;)V", tf_setInitialInputMode },
    { NJ_C_TEXTFIELD, "getInitialInputMode", "()Ljava/lang/String;", tf_getInitialInputMode },
    { NJ_C_TEXTFIELD, "njText", "()Ljava/lang/String;", tf_njText },
    { NJ_C_TEXTFIELD, "njHeight", "(I)I", tf_njHeight },
    { NJ_C_TEXTFIELD, "getCaretPosition", "()I", tf_getCaretPosition },

    { NJ_C_DATEFIELD, "<init>", "(Ljava/lang/String;I)V", df_init },
    { NJ_C_DATEFIELD, "<init>", "(Ljava/lang/String;ILjava/util/TimeZone;)V", df_init_zone },
    { NJ_C_DATEFIELD, "getDate", "()Ljava/util/Date;", df_getDate },
    { NJ_C_DATEFIELD, "setDate", "(Ljava/util/Date;)V", df_setDate },
    { NJ_C_DATEFIELD, "getTimeZone", "()Ljava/util/TimeZone;", df_getTimeZone },
    { NJ_C_DATEFIELD, "setTimeZone", "(Ljava/util/TimeZone;)V", df_setTimeZone },
    { NJ_C_DATEFIELD, "setInputMode", "(I)V", df_setInputMode },
    { NJ_C_DATEFIELD, "getInputMode", "()I", df_getInputMode },
    { NJ_C_DATEFIELD, "njText", "()Ljava/lang/String;", df_njText },
    { NJ_C_DATEFIELD, "njHeight", "(I)I", df_njHeight },

    { NJ_C_SPACER, "<init>", "(II)V", spacer_init },
    { NJ_C_SPACER, "setMinimumSize", "(II)V", spacer_setMinimumSize },
    { NJ_C_SPACER, "njText", "()Ljava/lang/String;", item_njText },
    { NJ_C_SPACER, "njHeight", "(I)I", spacer_njHeight },

    { NJ_C_FORM, "<init>", "(Ljava/lang/String;)V", form_init },
    { NJ_C_FORM, "<init>", "(Ljava/lang/String;[L" NJ_C_ITEM ";)V", form_init_items },
    { NJ_C_FORM, "append", "(Ljava/lang/String;)I", form_append_str },
    { NJ_C_FORM, "append", "(L" NJ_C_IMAGE ";)I", form_append_img },
    { NJ_C_FORM, "append", "(L" NJ_C_ITEM ";)I", form_append_item },
    { NJ_C_FORM, "insert", "(ILjava/lang/String;)V", form_insert_str },
    { NJ_C_FORM, "insert", "(IL" NJ_C_IMAGE ";)V", form_insert_img },
    { NJ_C_FORM, "insert", "(IL" NJ_C_ITEM ";)V", form_insert_item },
    { NJ_C_FORM, "delete", "(I)V", form_delete },
    { NJ_C_FORM, "deleteAll", "()V", form_deleteAll },
    { NJ_C_FORM, "size", "()I", form_size },
    { NJ_C_FORM, "get", "(I)L" NJ_C_ITEM ";", form_get },
    { NJ_C_FORM, "set", "(IL" NJ_C_ITEM ";)V", form_set },
    { NJ_C_FORM, "setItemStateListener", "(L" NJ_C_ITEMSTATELISTENER ";)V", form_setItemStateListener },

    { NJ_C_LIST, "<init>", "(Ljava/lang/String;I)V", list_init },
    { NJ_C_LIST, "<init>", "(Ljava/lang/String;I[Ljava/lang/String;[L" NJ_C_IMAGE ";)V", list_init_arrays },
    { NJ_C_LIST, "getType", "()I", list_getType },
    { NJ_C_LIST, "append", "(Ljava/lang/String;)I", list_append_str },
    { NJ_C_LIST, "append", "(Ljava/lang/String;L" NJ_C_IMAGE ";)I", list_append_img },
    { NJ_C_LIST, "insert", "(ILjava/lang/String;)V", list_insert_str },
    { NJ_C_LIST, "insert", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", list_insert_img },
    { NJ_C_LIST, "delete", "(I)V", list_delete },
    { NJ_C_LIST, "deleteAll", "()V", list_deleteAll },
    { NJ_C_LIST, "size", "()I", list_size },
    { NJ_C_LIST, "getString", "(I)Ljava/lang/String;", list_getString },
    { NJ_C_LIST, "setString", "(ILjava/lang/String;)V", list_setString },
    { NJ_C_LIST, "getImage", "(I)L" NJ_C_IMAGE ";", list_getImage },
    { NJ_C_LIST, "setImage", "(IL" NJ_C_IMAGE ";)V", list_setImage },
    { NJ_C_LIST, "getSelectedIndex", "()I", list_getSelectedIndex },
    { NJ_C_LIST, "setSelectedIndex", "(I)V", list_setSelectedIndex },
    { NJ_C_LIST, "setSelectedIndex", "(IZ)V", list_setSelectedIndex2 },
    { NJ_C_LIST, "isSelected", "(I)Z", list_isSelected },
    { NJ_C_LIST, "setSelectedFlags", "([Z)V", list_setSelectedFlags },
    { NJ_C_LIST, "set", "(ILjava/lang/String;L" NJ_C_IMAGE ";)V", list_set },
    { NJ_C_LIST, "setSelectCommand", "(L" NJ_C_COMMAND ";)V", list_setSelectCommand },
    { NJ_C_LIST, "getSelectedFlags", "([Z)I", list_getSelectedFlags },
    { NJ_C_LIST, "setFitPolicy", "(I)V", list_setFitPolicy },
    { NJ_C_LIST, "getFitPolicy", "()I", list_getFitPolicy },
    { NJ_C_LIST, "setFont", "(IL" NJ_C_FONT ";)V", list_setFont },
    { NJ_C_LIST, "getFont", "(I)L" NJ_C_FONT ";", list_getFont },
    { NJ_C_LIST, "getSelectCommand", "()L" NJ_C_COMMAND ";", list_getSelectCommand },

    { NJ_C_TEXTBOX, "<init>", "(Ljava/lang/String;Ljava/lang/String;II)V", tb_init },
    { NJ_C_TEXTBOX, "getString", "()Ljava/lang/String;", tb_getString },
    { NJ_C_TEXTBOX, "setString", "(Ljava/lang/String;)V", tb_setString },
    { NJ_C_TEXTBOX, "getChars", "([C)I", tb_getChars },
    { NJ_C_TEXTBOX, "insert", "(Ljava/lang/String;I)V", tb_insert_str },
    { NJ_C_TEXTBOX, "setChars", "([CII)V", tb_setChars },
    { NJ_C_TEXTBOX, "insert", "([CIII)V", tb_insert },
    { NJ_C_TEXTBOX, "delete", "(II)V", tb_delete },
    { NJ_C_TEXTBOX, "size", "()I", tb_size },
    { NJ_C_TEXTBOX, "getMaxSize", "()I", tb_getMaxSize },
    { NJ_C_TEXTBOX, "setMaxSize", "(I)I", tb_setMaxSize },
    { NJ_C_TEXTBOX, "getConstraints", "()I", tb_getConstraints },
    { NJ_C_TEXTBOX, "setConstraints", "(I)V", tb_setConstraints },
    { NJ_C_TEXTBOX, "setInitialInputMode", "(Ljava/lang/String;)V", tb_setInitialInputMode },
    { NJ_C_TEXTBOX, "setTicker", "(L" NJ_C_TICKER ";)V", tb_setTicker },
    { NJ_C_TEXTBOX, "getTicker", "()L" NJ_C_TICKER ";", tb_getTicker },
    { NJ_C_TEXTBOX, "getCaretPosition", "()I", tb_getCaretPosition },

    { NJ_C_ALERT, "<init>", "(Ljava/lang/String;)V", alert_init1 },
    { NJ_C_ALERT, "<init>", "(Ljava/lang/String;Ljava/lang/String;L" NJ_C_IMAGE ";L" NJ_C_ALERTTYPE ";)V", alert_init4 },
    { NJ_C_ALERT, "getType", "()L" NJ_C_ALERTTYPE ";", alert_getType },
    { NJ_C_ALERT, "setType", "(L" NJ_C_ALERTTYPE ";)V", alert_setType },
    { NJ_C_ALERT, "getString", "()Ljava/lang/String;", alert_getString },
    { NJ_C_ALERT, "setString", "(Ljava/lang/String;)V", alert_setString },
    { NJ_C_ALERT, "getImage", "()L" NJ_C_IMAGE ";", alert_getImage },
    { NJ_C_ALERT, "setImage", "(L" NJ_C_IMAGE ";)V", alert_setImage },
    { NJ_C_ALERT, "getTimeout", "()I", alert_getTimeout },
    { NJ_C_ALERT, "setTimeout", "(I)V", alert_setTimeout },
    { NJ_C_ALERT, "getDefaultTimeout", "()I", alert_getDefaultTimeout },
    { NJ_C_ALERT, "setDefaultTimeout", "(I)V", alert_setDefaultTimeout },
    { NJ_C_ALERT, "addCommand", "(L" NJ_C_COMMAND ";)V", d_addCommand },
    { NJ_C_ALERT, "removeCommand", "(L" NJ_C_COMMAND ";)V", d_removeCommand },
    { NJ_C_ALERT, "setCommandListener", "(L" NJ_C_COMMANDLISTENER ";)V", d_setCommandListener },
    { NJ_C_ALERT, "setIndicator", "(L" NJ_C_GAUGE ";)V", alert_setIndicator },
    { NJ_C_ALERT, "getIndicator", "()L" NJ_C_GAUGE ";", alert_getIndicator },

    { NJ_C_ALERTTYPE, "<init>", "()V", alerttype_init0 },
    { NJ_C_ALERTTYPE, "<init>", "(I)V", alerttype_init },
    { NJ_C_ALERTTYPE, "playSound", "(L" NJ_C_DISPLAY ";)Z", alerttype_playSound },
    { NJ_C_ALERTTYPE, "getTypeName", "(L" NJ_C_ALERTTYPE ";)Ljava/lang/String;", alerttype_getTypeName },
    { NJ_C_ALERTTYPE, "getTypeName", "()Ljava/lang/String;", alerttype_getTypeName },

    { NJ_C_DISPLAY, "<init>", "()V", no_public_constructor },
    { NJ_C_DISPLAY, "getDisplay", "(Ljavax/microedition/midlet/MIDlet;)L" NJ_C_DISPLAY ";", disp_getDisplay },
    { NJ_C_DISPLAY, "setCurrent", "(L" NJ_C_DISPLAYABLE ";)V", disp_setCurrent },
    { NJ_C_DISPLAY, "setCurrent", "(L" NJ_C_ALERT ";L" NJ_C_DISPLAYABLE ";)V", disp_setCurrent_alert },
    { NJ_C_DISPLAY, "setCurrentItem", "(L" NJ_C_ITEM ";)V", disp_setCurrentItem },
    { NJ_C_DISPLAY, "getCurrent", "()L" NJ_C_DISPLAYABLE ";", disp_getCurrent },
    { NJ_C_DISPLAY, "callSerially", "(Ljava/lang/Runnable;)V", disp_callSerially },
    { NJ_C_DISPLAY, "isColor", "()Z", disp_isColor },
    { NJ_C_DISPLAY, "numColors", "()I", disp_numColors },
    { NJ_C_DISPLAY, "numAlphaLevels", "()I", disp_numAlphaLevels },
    { NJ_C_DISPLAY, "flashBacklight", "(I)Z", disp_flashBacklight },
    { NJ_C_DISPLAY, "flashBacklight", "(I)V", disp_flashBacklight },
    { NJ_C_DISPLAY, "isColor", "()Z", disp_isColor },
    { NJ_C_DISPLAY, "numColors", "()I", disp_numColors },
    { NJ_C_DISPLAY, "numAlphaLevels", "()I", disp_numAlphaLevels },
    { NJ_C_DISPLAY, "vibrate", "(I)Z", disp_vibrate },
    { NJ_C_DISPLAY, "vibrate", "(I)Z", disp_vibrate },
    { NJ_C_DISPLAY, "getBestImageWidth", "(I)I", disp_getBestImageWidth },
    { NJ_C_DISPLAY, "getBestImageHeight", "(I)I", disp_getBestImageHeight },
    { NJ_C_DISPLAY, "getColor", "(I)I", disp_getColor },
    { NJ_C_DISPLAY, "getColor", "(I)Z", disp_getColor_bool },
    { NJ_C_DISPLAY, "getBorderStyle", "(Z)I", disp_getBorderStyle }
};
const int nj_lib_lcdui_count =
    (int)(sizeof(nj_lib_lcdui_table) / sizeof(nj_lib_lcdui_table[0]));

/* ================================================================== */
/* Late static initialisation                                          */
/* ================================================================== */
/*
 * A builtin class has no bytecode and therefore no <clinit> and no
 * ConstantValue attributes, so everything that would be `static final int X = n`
 * in Java is written into the static slot here.  This runs from
 * nj_lib_late_init() once every builtin class has been created and linked, and
 * because the slots live in vm->statics nothing survives nj_vm_destroy().
 */
static void lcdui_const_int(nj_vm *vm, const char *cls, const char *name,
                            nj_s4 value)
{
    nj_field *f = nj_field_lookup(vm, cls, name, D_INT, 1);
    if (f) {
        nj_field_write_int(vm, NULL, f, value);
    }
}

/*
 * Build one AlertType singleton and store it in its static field.
 *
 * NOTE: late init runs before the VM is marked running, so nj_call() cannot be
 * used here - it would return NJ_ERR_STATE and the singleton would silently stay
 * null.  The objects are therefore filled in field by field, which is what the
 * constructor native does anyway.
 */
static void lcdui_alert_type(nj_vm *vm, const char *field, nj_s4 kind)
{
    nj_ref t = nj_object_new(vm, NJ_C_ALERTTYPE);

    if (!t) {
        nj_clear_exception(vm);
        return;
    }
    fput(vm, t, NJ_C_ALERTTYPE, "atType", D_INT, kind);
    rputs(vm, NJ_C_ALERTTYPE, field, "L" NJ_C_ALERTTYPE ";", t);
}

/* Build the List.SELECT_COMMAND singleton. */
/* Fill in a Command directly (see the note on lcdui_alert_type). */
static nj_ref lcdui_make_command(nj_vm *vm, const char *label_text, nj_s4 type,
                                 nj_s4 priority)
{
    nj_ref c = nj_object_new(vm, NJ_C_COMMAND);
    nj_ref label;

    if (!c) {
        nj_clear_exception(vm);
        return NULL;
    }
    label = nj_string_new(vm, label_text);
    if (!label) {
        nj_clear_exception(vm);
        return NULL;
    }
    fput(vm, c, NJ_C_COMMAND, "cmdType", D_INT, type);
    rput(vm, c, NJ_C_COMMAND, "cmdLabel", D_STR, label);
    fput(vm, c, NJ_C_COMMAND, "cmdPriority", D_INT, priority);
    fput(vm, c, NJ_C_COMMAND, "cmdLongLabel", D_INT, 0);
    rput(vm, c, NJ_C_COMMAND, "cmdLong", D_STR, NULL);
    fput(vm, c, NJ_C_COMMAND, "cmdMnemonic", D_INT, 0);
    return c;
}

static void lcdui_select_command(nj_vm *vm)
{
    nj_ref c = lcdui_make_command(vm, "Select", 8 /* Command.ITEM */, 0);
    if (c) {
        rputs(vm, NJ_C_LIST, "SELECT_COMMAND", D_CMD, c);
    }
}

/*
 * The LCDUI half of nj_lib_late_init().  Exported so nj_lib_system.c can call
 * it with one line; it is deliberately idempotent and safe to call before any
 * MIDlet exists.
 */
nj_status nj_lcdui_late_init(nj_vm *vm)
{
    if (!vm) {
        return NJ_ERR;
    }

    /* ---- Font ---- */
    lcdui_const_int(vm, NJ_C_FONT, "FACE_SYSTEM",       0);
    lcdui_const_int(vm, NJ_C_FONT, "FACE_MONOSPACED",   32);
    lcdui_const_int(vm, NJ_C_FONT, "FACE_MONOSPACE",    32);
    lcdui_const_int(vm, NJ_C_FONT, "FACE_PROPORTIONAL", 64);
    lcdui_const_int(vm, NJ_C_FONT, "STYLE_PLAIN",       0);
    lcdui_const_int(vm, NJ_C_FONT, "STYLE_BOLD",        1);
    lcdui_const_int(vm, NJ_C_FONT, "STYLE_ITALIC",      2);
    lcdui_const_int(vm, NJ_C_FONT, "STYLE_UNDERLINED",  4);
    lcdui_const_int(vm, NJ_C_FONT, "SIZE_SMALL",        8);
    lcdui_const_int(vm, NJ_C_FONT, "SIZE_MEDIUM",       0);
    lcdui_const_int(vm, NJ_C_FONT, "SIZE_LARGE",        16);

    /* ---- Graphics anchors and styles ---- */
    /*
     * These are the values MIDP 2.0 defines, and they are NOT free choices: a
     * MIDlet compiles Graphics.LEFT into a literal, so a runtime that calls it
     * something else answers a different question than the caller asked.
     *
     * They are also, deliberately, the same numbers as NJ_ANCHOR_* in
     * include/nj2me/nj_gfx.h, so no translation is needed for the horizontal
     * half.  The evidence is a scan of 12476 compiled classes from the 395
     * titles in tests/games/, collecting the constant that precedes every
     * drawString/drawImage/drawRegion call: 20 (TOP|LEFT) leads with 11342
     * occurrences, then 0, 17 (TOP|HCENTER), 3 (HCENTER|VCENTER), 36
     * (BOTTOM|LEFT), 33, 40 (BOTTOM|RIGHT), 24 (TOP|RIGHT), 68
     * (BASELINE|LEFT).  Every one is a legal MIDP anchor under THIS numbering
     * and several are illegal under any other -- 20 would be RIGHT|VCENTER,
     * which MIDP forbids for text.
     *
     * A commit once "corrected" these to LEFT 1 / HCENTER 2 / RIGHT 4 / TOP 8
     * with a matching translation, on the theory that the renderer's numbering
     * was private.  It made things worse: MIDlets inlined the real values while
     * the validator rejected them (HCENTER|VCENTER became LEFT|HCENTER,
     * "contradictory"), so titles threw IllegalArgumentException on every
     * frame instead of drawing.
     *
     * Whatever these numbers are, tools/midp_stubs.py must say the same thing,
     * because javac inlines the stub's value into the MIDlet.
     */
    lcdui_const_int(vm, NJ_C_GRAPHICS, "HCENTER",  1);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "VCENTER",  2);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "LEFT",     4);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "RIGHT",    8);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "TOP",      16);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "BOTTOM",   32);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "BASELINE", 64);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "SOLID",    0);
    lcdui_const_int(vm, NJ_C_GRAPHICS, "DOTTED",   1);

    /* ---- Canvas key codes and game actions ---- */
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM0",  48);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM1",  49);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM2",  50);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM3",  51);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM4",  52);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM5",  53);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM6",  54);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM7",  55);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM8",  56);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_NUM9",  57);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_STAR",  42);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_POUND", 35);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_UP",    -1);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_DOWN",  -2);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_LEFT",  -3);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_RIGHT", -4);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_FIRE",  -5);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_SOFTKEY1", -6);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_SOFTKEY2", -7);
    lcdui_const_int(vm, NJ_C_CANVAS, "KEY_SOFTKEY3", -8);
    lcdui_const_int(vm, NJ_C_CANVAS, "UP",    1);
    lcdui_const_int(vm, NJ_C_CANVAS, "DOWN",  6);
    lcdui_const_int(vm, NJ_C_CANVAS, "LEFT",  2);
    lcdui_const_int(vm, NJ_C_CANVAS, "RIGHT", 5);
    lcdui_const_int(vm, NJ_C_CANVAS, "FIRE",  8);
    lcdui_const_int(vm, NJ_C_CANVAS, "GAME_A", 9);
    lcdui_const_int(vm, NJ_C_CANVAS, "GAME_B", 10);
    lcdui_const_int(vm, NJ_C_CANVAS, "GAME_C", 11);
    lcdui_const_int(vm, NJ_C_CANVAS, "GAME_D", 12);

    /* ---- Command ---- */
    lcdui_const_int(vm, NJ_C_COMMAND, "SCREEN", 1);
    lcdui_const_int(vm, NJ_C_COMMAND, "BACK",   2);
    lcdui_const_int(vm, NJ_C_COMMAND, "CANCEL", 3);
    lcdui_const_int(vm, NJ_C_COMMAND, "OK",     4);
    lcdui_const_int(vm, NJ_C_COMMAND, "HELP",   5);
    lcdui_const_int(vm, NJ_C_COMMAND, "STOP",   6);
    lcdui_const_int(vm, NJ_C_COMMAND, "EXIT",   7);
    lcdui_const_int(vm, NJ_C_COMMAND, "ITEM",   8);
    lcdui_const_int(vm, NJ_C_COMMAND, "PRIORITY_1", 1);
    lcdui_const_int(vm, NJ_C_COMMAND, "PRIORITY_2", 2);

    /* ---- Item layout ---- */
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_DEFAULT",         0);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_LEFT",            1);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_RIGHT",           2);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_CENTER",          3);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_TOP",             16);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_BOTTOM",          32);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_VCENTER",         48);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_NEWLINE_BEFORE",  256);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_NEWLINE_AFTER",   512);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_SHRINK",          1024);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_VSHRINK",         4096);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_EXPAND",          2048);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_VEXPAND",         8192);
    lcdui_const_int(vm, NJ_C_ITEM, "LAYOUT_2",               16384);

    /* ---- CustomItem interaction modes ---- */
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "NONE",                0);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "TRAVERSE_HORIZONTAL", 1);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "TRAVERSE_VERTICAL",   2);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "KEY_PRESS",           4);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "KEY_RELEASE",         8);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "KEY_REPEAT",          16);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "POINTER_PRESS",       32);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "POINTER_RELEASE",     64);
    lcdui_const_int(vm, NJ_C_CUSTOMITEM, "POINTER_DRAG",        128);

    /* ---- StringItem / ImageItem ---- */
    lcdui_const_int(vm, NJ_C_STRINGITEM, "PLAIN",     0);
    lcdui_const_int(vm, NJ_C_STRINGITEM, "HYPERLINK", 1);
    lcdui_const_int(vm, NJ_C_STRINGITEM, "BUTTON",    2);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_DEFAULT", 0);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_LEFT",    1);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_RIGHT",   2);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_CENTER",  3);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_NEWLINE_BEFORE", 256);
    lcdui_const_int(vm, NJ_C_IMAGEITEM, "LAYOUT_NEWLINE_AFTER",  512);

    /* ---- Gauge ---- */
    lcdui_const_int(vm, NJ_C_GAUGE, "INDEFINITE",             -1);
    lcdui_const_int(vm, NJ_C_GAUGE, "CONTINUOUS_IDLE",         0);
    lcdui_const_int(vm, NJ_C_GAUGE, "INCREMENTAL_IDLE",        1);
    lcdui_const_int(vm, NJ_C_GAUGE, "CONTINUOUS_RUNNING",      2);
    lcdui_const_int(vm, NJ_C_GAUGE, "INCREMENTAL_UPDATING",    3);

    /* ---- ChoiceGroup / List ---- */
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "EXCLUSIVE", NJ_CHOICE_EXCLUSIVE);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "MULTIPLE",  NJ_CHOICE_MULTIPLE);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "IMPLICIT",  NJ_CHOICE_IMPLICIT);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "POPUP",     NJ_CHOICE_POPUP);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "TEXT_WRAP_DEFAULT", 0);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "TEXT_WRAP_ON",      1);
    lcdui_const_int(vm, NJ_C_CHOICEGROUP, "TEXT_WRAP_OFF",     2);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "EXCLUSIVE", 1);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "MULTIPLE", 2);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "IMPLICIT", 3);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "POPUP", 4);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "TEXT_WRAP_DEFAULT", 0);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "TEXT_WRAP_ON", 1);
    lcdui_const_int(vm, "javax/microedition/lcdui/Choice", "TEXT_WRAP_OFF", 2);
    lcdui_const_int(vm, NJ_C_ALERT, "FOREVER", -2);
    lcdui_const_int(vm, NJ_C_LIST, "EXCLUSIVE", NJ_CHOICE_EXCLUSIVE);
    lcdui_const_int(vm, NJ_C_LIST, "MULTIPLE",  NJ_CHOICE_MULTIPLE);
    lcdui_const_int(vm, NJ_C_LIST, "IMPLICIT",  NJ_CHOICE_IMPLICIT);

    lcdui_const_int(vm, NJ_C_LIST, "TEXT_WRAP_DEFAULT", 0);
    lcdui_const_int(vm, NJ_C_LIST, "TEXT_WRAP_ON",      1);
    lcdui_const_int(vm, NJ_C_LIST, "TEXT_WRAP_OFF",     2);

    /* ---- TextField / TextBox ---- */
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "ANY",         0);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "EMAILADDR",   1);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "NUMERIC",     2);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "PHONENUMBER", 3);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "URL",         4);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "DECIMAL",     5);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "PASSWORD",    0x10000);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "UNEDITABLE",  0x20000);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "SENSITIVE",   0x40000);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "NON_PREDICTIVE", 0x80000);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "INITIAL_CAPS_WORD", 0x100000);
    lcdui_const_int(vm, NJ_C_TEXTFIELD, "INITIAL_CAPS_SENTENCE", 0x200000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "ANY",         0);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "EMAILADDR",   1);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "NUMERIC",     2);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "PHONENUMBER", 3);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "URL",         4);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "DECIMAL",     5);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "PASSWORD",    0x10000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "UNEDITABLE",  0x20000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "SENSITIVE",   0x40000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "NON_PREDICTIVE", 0x80000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "INITIAL_CAPS_WORD", 0x100000);
    lcdui_const_int(vm, NJ_C_TEXTBOX, "INITIAL_CAPS_SENTENCE", 0x200000);

    /* ---- DateField ---- */
    lcdui_const_int(vm, NJ_C_DATEFIELD, "DATE",      1);
    lcdui_const_int(vm, NJ_C_DATEFIELD, "TIME",      2);
    lcdui_const_int(vm, NJ_C_DATEFIELD, "DATE_TIME", 3);

    /* ---- Display ---- */
    lcdui_const_int(vm, NJ_C_DISPLAY, "LIST_ELEMENT",  0);
    lcdui_const_int(vm, NJ_C_DISPLAY, "TEXT_ELEMENT",  1);
    lcdui_const_int(vm, NJ_C_DISPLAY, "IMAGE_ELEMENT", 2);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_BACKGROUND",             0);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_FOREGROUND",             1);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_HIGHLIGHTED_BACKGROUND", 2);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_HIGHLIGHTED_FOREGROUND", 3);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_BORDER",                 4);
    lcdui_const_int(vm, NJ_C_DISPLAY, "COLOR_HIGHLIGHTED_BORDER",     5);

    /* ---- the AlertType singletons and the List select command ---- */
    lcdui_alert_type(vm, "INFO",         0);
    lcdui_alert_type(vm, "WARNING",      1);
    lcdui_alert_type(vm, "ERROR",        2);
    lcdui_alert_type(vm, "ALARM",        3);
    lcdui_alert_type(vm, "CONFIRMATION", 4);
    lcdui_select_command(vm);
    sput(vm, NJ_C_ALERT, "sDefaultTimeout", D_INT, 2000);

    /* The default Alert type is INFO, and DISMISS_COMMAND is what an Alert
     * with OK/BACK semantics delivers; both are singletons. */
    {
        nj_ref dismiss = lcdui_make_command(vm, "Dismiss", 4 /* Command.OK */, 0);
        if (dismiss) {
            rputs(vm, NJ_C_ALERT, "DISMISS_COMMAND", D_CMD, dismiss);
        }
    }

    /* Make sure the font registry exists so the first paint has metrics. */
    if (!vm->fonts.initialized) {
        nj_fontset_init(&vm->fonts);
    }
    return NJ_OK;
}

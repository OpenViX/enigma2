#define PNG_SKIP_SETJMP_CHECK
#include <zlib.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <lib/base/cfile.h>
#include <lib/base/wrappers.h>
#include <lib/gdi/epng.h>
#include <lib/gdi/pixmapcache.h>
#include <unistd.h>
#include <lib/base/estring.h>

#include <algorithm>
#include <math.h>
#include <map>
#include <vector>
#include <string.h>
#include <string>
#include <lib/base/elock.h>

extern "C" {
#include <jpeglib.h>
}

#include <nanosvg.h>
#include <nanosvgrast.h>

#include <webp/decode.h>

// Thread-safe half of loadPNG(): read and convert the file into plain memory (`out.ok` tells whether it worked).
void pngDecodeToBuffer(const char *filename, PngDecoded &out)
{
	out = PngDecoded();

	CFile fp(filename, "rb");

	if (!fp)
	{
		eDebug("[ePNG] couldn't open %s", filename );
		return;
	}
	{
		__u8 header[8];
		if (!fread(header, 8, 1, fp))
		{
			eDebug("[ePNG] failed to get png header");
			return;
		}
		if (png_sig_cmp(header, 0, 8))
		{
			eDebug("[ePNG] header size mismatch");
			return;
		}
	}
	png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, 0, 0, 0);
	if (!png_ptr)
	{
		eDebug("[ePNG] failed to create read struct");
		return;
	}
	png_infop info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr)
	{
		eDebug("[ePNG] failed to create info struct");
		png_destroy_read_struct(&png_ptr, (png_infopp)0, (png_infopp)0);
		return;
	}
	png_infop end_info = png_create_info_struct(png_ptr);
	if (!end_info)
	{
		eDebug("[ePNG] failed to create end info struct");
		png_destroy_read_struct(&png_ptr, &info_ptr, (png_infopp)NULL);
		return;
	}
	if (setjmp(png_jmpbuf(png_ptr)))
	{
		eDebug("[ePNG] png setjump failed or activated");
		png_destroy_read_struct(&png_ptr, &info_ptr, &end_info);
		return; // out.ok is only set once the pixels are read, a failure in png_read_end() still leaves a usable image
	}
	png_init_io(png_ptr, fp);
	png_set_sig_bytes(png_ptr, 8);
	png_read_info(png_ptr, info_ptr);

	png_uint_32 width, height;
	int bit_depth;
	int color_type;
	int interlace_type;
	int channels;
	int trns;

	png_get_IHDR(png_ptr, info_ptr, &width, &height, &bit_depth, &color_type, &interlace_type, 0, 0);
	channels = png_get_channels(png_ptr, info_ptr);
	trns = png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS);
	//eDebug("[ePNG] %s: before %dx%dx%dbpcx%dchan coltyp=%d", filename, (int)width, (int)height, bit_depth, channels, color_type);

	/*
	 * gPixmaps use 8 bits per channel. rgb pixmaps are stored as abgr.
	 * So convert 1,2 and 4 bpc to 8bpc images that enigma can blit
	 * so add 'empty' alpha channel
	 * Expand G+tRNS to GA, RGB+tRNS to RGBA
	 */
	if (bit_depth == 16)
		png_set_strip_16(png_ptr);
	if (bit_depth < 8)
		png_set_packing (png_ptr);

	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
		png_set_expand_gray_1_2_4_to_8(png_ptr);
	if (color_type == PNG_COLOR_TYPE_GRAY && trns)
		png_set_tRNS_to_alpha(png_ptr);
	if ((color_type == PNG_COLOR_TYPE_GRAY && trns) || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
		png_set_gray_to_rgb(png_ptr);
		png_set_bgr(png_ptr);
	}

	if (color_type == PNG_COLOR_TYPE_RGB) {
		if (trns)
			png_set_tRNS_to_alpha(png_ptr);
		else
			png_set_add_alpha(png_ptr, 255, PNG_FILLER_AFTER);
	}

	if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_RGB_ALPHA)
		png_set_bgr(png_ptr);

	// Update the info structures after the transformations take effect
	if (interlace_type != PNG_INTERLACE_NONE)
		png_set_interlace_handling(png_ptr);  // needed before read_update_info()
	png_read_update_info (png_ptr, info_ptr);
	png_get_IHDR(png_ptr, info_ptr, &width, &height, &bit_depth, &color_type, 0, 0, 0);
	channels = png_get_channels(png_ptr, info_ptr);

	out.width = width;
	out.height = height;
	out.bpp = bit_depth * channels;
	out.rowbytes = png_get_rowbytes(png_ptr, info_ptr);
	out.pixels.assign(out.rowbytes * height, 0);

	png_bytep *rowptr = new png_bytep[height];
	for (unsigned int i = 0; i < height; i++)
		rowptr[i] = (png_byte*)out.pixels.data() + i * out.rowbytes;
	png_read_image(png_ptr, rowptr);

	delete [] rowptr;
	out.ok = true;

	if (color_type == PNG_COLOR_TYPE_RGBA || color_type == PNG_COLOR_TYPE_GA)
		out.transparent = true;
	else
	{
		png_bytep trans_alpha = NULL;
		int num_trans = 0;
		png_color_16p trans_color = NULL;

		png_get_tRNS(png_ptr, info_ptr, &trans_alpha, &num_trans, &trans_color);
		out.transparent = (trans_alpha != NULL);
	}

	int num_palette = -1, num_trans = -1;
	if (color_type == PNG_COLOR_TYPE_PALETTE) {
		if (png_get_valid(png_ptr, info_ptr, PNG_INFO_PLTE)) {
			png_color *palette;
			png_get_PLTE(png_ptr, info_ptr, &palette, &num_palette);
			out.setClut = true;
			if (num_palette) {
				out.clutColors = num_palette;
				out.clut.resize(num_palette);

				for (int i = 0; i < num_palette; i++) {
					out.clut[i].a = 0;
					out.clut[i].r = palette[i].red;
					out.clut[i].g = palette[i].green;
					out.clut[i].b = palette[i].blue;
				}

				if (trns) {
					png_byte *trans;
					png_get_tRNS(png_ptr, info_ptr, &trans, &num_trans, 0);
					for (int i = 0; i < num_trans; i++)
						out.clut[i].a = 255 - trans[i];
					for (int i = num_trans; i < num_palette; i++)
						out.clut[i].a = 0;
				}

			}
			else {
				out.clutColors = num_palette;
			}
		}
		else {
			out.setClut = true;
			out.clutColors = 0;
		}
	}
	else if (color_type == PNG_COLOR_TYPE_GRAY) {
		// Plain grayscale, no per-pixel alpha (GRAY+tRNS and GRAY_ALPHA above
		// already convert to RGB via png_set_gray_to_rgb, so they never reach
		// here) - this is still an 8bpp gPixmap like a PALETTE image, but
		// without this, surface->clut would be left completely unset.
		// gTextureManager's GLES texture upload (lib/gdi/egl/gtexture_manager.cpp)
		// treats ANY bpp==8 gPixmap with no clut as the font glyph atlas (a
		// single-channel coverage/alpha map) - the only other real producer
		// of a clut-less 8bpp surface - and uploads it as single-channel
		// GL_R8/GL_LUMINANCE accordingly. A plain grayscale PNG hitting that
		// same assumption gets its intensity values sampled as alpha against
		// whatever color a later draw call happens to bind, instead of being
		// displayed as its own color: confirmed as the cause of a skin's
		// "OtherEvent.png" EPG grid background rendering as streaky colored
		// noise on the GLES backend while looking correct on the CPU/FBDC one.
		// Giving it a real identity grayscale palette here - mirroring
		// convert_palette()'s own no-clut fallback in gpixmap.cpp (the CPU
		// blit path already treats a clut-less 8bpp source as identity
		// grayscale, which is why this only ever showed up on GLES) - makes
		// it an unambiguous palette image, so gTextureManager's existing
		// bpp==8-with-clut branch (built for indexed skin assets) handles it
		// correctly instead.
		out.setClut = true;
		out.clutColors = 256;
		out.clut.resize(256);
		for (int i = 0; i < 256; i++) {
			out.clut[i].a = 0; // opaque (enigma2's inverted alpha convention)
			out.clut[i].r = i;
			out.clut[i].g = i;
			out.clut[i].b = i;
		}
	}

	//eDebug("[ePNG] %s: after  %dx%dx%dbpcx%dchan coltyp=%d cols=%d trans=%d", filename, (int)width, (int)height, bit_depth, channels, color_type, num_palette, num_trans);

	png_read_end(png_ptr, end_info);
	png_destroy_read_struct(&png_ptr, &info_ptr, &end_info);
}

void pngDownscale(PngDecoded &d, int maxWidth)
{
	if (!d.ok || d.bpp != 32 || d.setClut || maxWidth <= 0 || d.width <= maxWidth || d.height <= 0)
		return;
	const int sw = d.width, sh = d.height, dw = maxWidth;
	const int dh = std::max(1, (int)(((long long)sh * dw + sw / 2) / sw));
	std::vector<unsigned char> out((size_t)dw * 4 * dh);
	const double xs = (double)sw / dw, ys = (double)sh / dh;
	for (int y = 0; y < dh; ++y)
	{
		const double sy0 = y * ys, sy1 = sy0 + ys;
		const int iy1 = std::min(sh, (int)ceil(sy1));
		for (int x = 0; x < dw; ++x)
		{
			const double sx0 = x * xs, sx1 = sx0 + xs;
			const int ix1 = std::min(sw, (int)ceil(sx1));
			double a = 0, r = 0, g = 0, b = 0, wsum = 0;
			for (int iy = (int)sy0; iy < iy1; ++iy)
			{
				const double wy = std::min(sy1, (double)iy + 1) - std::max(sy0, (double)iy);
				const unsigned char *row = d.pixels.data() + (size_t)iy * d.rowbytes;
				for (int ix = (int)sx0; ix < ix1; ++ix)
				{
					const double w = wy * (std::min(sx1, (double)ix + 1) - std::max(sx0, (double)ix));
					const unsigned char *p = row + (size_t)ix * 4;
					const double wa = w * p[3]; // colours weighted by alpha, so transparent pixels do not bleed their colour
					b += p[0] * wa;
					g += p[1] * wa;
					r += p[2] * wa;
					a += wa;
					wsum += w;
				}
			}
			unsigned char *o = out.data() + ((size_t)y * dw + x) * 4;
			if (a > 0 && wsum > 0)
			{
				o[0] = (unsigned char)(b / a + 0.5);
				o[1] = (unsigned char)(g / a + 0.5);
				o[2] = (unsigned char)(r / a + 0.5);
				o[3] = (unsigned char)(a / wsum + 0.5);
			}
			else
				o[0] = o[1] = o[2] = o[3] = 0;
		}
	}
	d.pixels.swap(out);
	d.width = dw;
	d.height = dh;
	d.rowbytes = (size_t)dw * 4;
}

// Main-thread half of loadPNG(): build the gPixmap (and register it in PixmapCache) from a decoded buffer.
ePtr<gPixmap> pngBufferToPixmap(const char *filename, PngDecoded &d, int accel, int cached)
{
	ePtr<gPixmap> result;
	if (!d.ok || d.width <= 0 || d.height <= 0)
		return result;

	// PNG accel follows the exact same rule on every backend - accelAuto's
	// own size gate (is_a_candidate_for_accel(), gpixmap.cpp) already decides
	// whether a given image is worth accelerating; no EGL-specific override.
	int png_accel = accel;
	// Diagnostic only: ENIGMA_PNG_NOACCEL=1 forces plain heap memory for PNGs, to
	// tell whether a texture built from an accelerated (ION) PNG pixmap that
	// reads as all zeros at upload time is what blackens images.
	static const bool s_png_noaccel = getenv("ENIGMA_PNG_NOACCEL") && atoi(getenv("ENIGMA_PNG_NOACCEL")) != 0;
	if (s_png_noaccel)
		png_accel = gPixmap::accelNever;
	result = new gPixmap(d.width, d.height, d.bpp, cached ? PixmapCache::PixmapDisposed : NULL, png_accel);
	result->isPNG = true;
	gUnmanagedSurface *surface = result->surface;

	const size_t copy = std::min<size_t>(d.rowbytes, (size_t)surface->stride);
	for (int y = 0; y < d.height; ++y)
		memcpy((unsigned char*)surface->data + (size_t)y * surface->stride, d.pixels.data() + (size_t)y * d.rowbytes, copy);
	surface->transparent = d.transparent;

	if (d.setClut)
	{
		if (!d.clut.empty())
		{
			surface->clut.data = new gRGB[d.clut.size()];
			memcpy(surface->clut.data, d.clut.data(), d.clut.size() * sizeof(gRGB));
		}
		else
			surface->clut.data = 0;
		surface->clut.colors = d.clutColors;
		surface->clut.start = 0;
	}

	if (cached)
		PixmapCache::Set(filename, result);
	return result;
}

/* TODO: I wonder why this function ALWAYS returns 0 */
int loadPNG(ePtr<gPixmap> &result, const char *filename, int accel, int cached)
{
	if (cached && (result = PixmapCache::Get(filename)))
		return 0;

	PngDecoded decoded;
	pngDecodeToBuffer(filename, decoded);
	result = pngBufferToPixmap(filename, decoded, accel, cached);
	return 0;
}

struct my_error_mgr {
	struct jpeg_error_mgr pub;
	jmp_buf setjmp_buffer;
};

typedef struct my_error_mgr * my_error_ptr;

static void
my_error_exit (j_common_ptr cinfo)
{
	my_error_ptr myerr = (my_error_ptr) cinfo->err;
	(*cinfo->err->output_message) (cinfo);
	longjmp(myerr->setjmp_buffer, 1);
}

int loadJPG(ePtr<gPixmap> &result, const char *filename, int cached)
{
	return loadJPG(result, filename, ePtr<gPixmap>(), cached);
}

int loadJPG(ePtr<gPixmap> &result, const char *filename, ePtr<gPixmap> alpha, int cached)
{
	if (cached && (result = PixmapCache::Get(filename)))
		return 0;

	struct jpeg_decompress_struct cinfo;
	struct my_error_mgr jerr;
	JSAMPARRAY buffer;
	int row_stride;
	CFile infile(filename, "rb");
	result = 0;

	if (alpha)
	{
		if (alpha->surface->bpp != 8)
		{
			eWarning("[loadJPG] alpha channel for jpg must be 8bit");
			alpha = 0;
		}
	}

	if (!infile)
		return -1;
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = my_error_exit;
	if (setjmp(jerr.setjmp_buffer)) {
		result = 0;
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}
	jpeg_create_decompress(&cinfo);
	jpeg_stdio_src(&cinfo, infile);
	(void) jpeg_read_header(&cinfo, TRUE);
	cinfo.out_color_space = JCS_RGB;
	cinfo.scale_denom = 1;

	(void) jpeg_start_decompress(&cinfo);

	int grayscale = cinfo.output_components == 1;

	if (alpha)
	{
		if (((int)cinfo.output_width != alpha->surface->x) || ((int)cinfo.output_height != alpha->surface->y))
		{
			eWarning("[loadJPG] alpha channel size (%dx%d) must match jpeg size (%dx%d)", alpha->surface->x, alpha->surface->y, cinfo.output_width, cinfo.output_height);
			alpha = 0;
		}
		if (grayscale)
		{
			eWarning("[loadJPG] we don't support grayscale + alpha at the moment");
			alpha = 0;
		}
	}

	// accelNever on the GLES/EGL backend specifically, not the accelAuto
	// default: JPEGs are typically large photos (posters, backdrops,
	// thumbnails) rather than small icons/logos, so at accelAuto's size gate
	// they were exactly the images actually competing for gAccel's
	// fixed-size accel pool (loadPNG() above gets the identical override for
	// the identical reason - a large cover/poster cached as .png hits this
	// just as hard as one cached as .jpg). On GLES that pool and the vendor
	// GPU driver's own internal texture memory allocations draw from the
	// same limited system ION budget (confirmed: this crash - the driver's
	// own ION allocation failing with a NULL-deref inside libv3ddriver.so -
	// only reproduces with the GLES backend, not the CPU/FBDC one), and
	// every decoded pixmap gets uploaded to a GPU texture via glTexImage2D
	// regardless of whether its source was accel-backed
	// (gTextureManager::createTextureFromPixmap()'s CPU-upload path handles
	// heap-backed surfaces exactly as well as the DMA-BUF fast path handles
	// accel-backed ones) - so accel-backed CPU memory buys JPEGs little on
	// GLES while large ones alone can exhaust the pool. The non-GLES
	// renderer has no such second ION consumer and has always used
	// accelAuto here without issue, so it's untouched - gPixmap::blit()'s
	// hardware-accelerated path (gpixmap.cpp/accel.cpp) there still
	// requires both source and destination to be accel-backed, so this
	// keeps JPEG resize/blend hardware-accelerated exactly as before on
	// that backend, matching PNG's unchanged behavior on that backend too.
#ifdef HAVE_EGL
	int jpeg_accel = gPixmap::accelNever;
#else
	int jpeg_accel = gPixmap::accelAuto;
#endif
	result = new gPixmap(cinfo.output_width, cinfo.output_height, grayscale ? 8 : 32, cached ? PixmapCache::PixmapDisposed : NULL, jpeg_accel);
	result->surface->transparent = false;
	row_stride = cinfo.output_width * cinfo.output_components;
	buffer = (*cinfo.mem->alloc_sarray)((j_common_ptr) &cinfo, JPOOL_IMAGE, row_stride, 1);
	while (cinfo.output_scanline < cinfo.output_height) {
		int y = cinfo.output_scanline;
		(void) jpeg_read_scanlines(&cinfo, buffer, 1);
		unsigned char *dst = ((unsigned char*)result->surface->data) + result->surface->stride * y;
		unsigned char *src = (unsigned char*)buffer[0];
		unsigned char *palpha = alpha ? ((unsigned char*)alpha->surface->data + alpha->surface->stride * y) : 0;
		if (grayscale)
			memcpy(dst, src, cinfo.output_width);
		else
		{
			if (palpha)
			{
				for (int x = (int)cinfo.output_width; x != 0; --x)
				{
					*dst++ = src[2];
					*dst++ = src[1];
					*dst++ = src[0];
					*dst++ = *palpha++;
					src += 3;
				}
			}
			else
			{
				for (int x = (int)cinfo.output_width; x != 0; --x)
				{
					*dst++ = src[2];
					*dst++ = src[1];
					*dst++ = src[0];
					*dst++ = 0xFF;
					src += 3;
				}
			}
		}
	}

	if (cached)
		PixmapCache::Set(filename, result);

	(void) jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);
	return 0;
}

static int savePNGto(FILE *fp, gPixmap *pixmap)
{
	gUnmanagedSurface *surface = pixmap->surface;
	if (!surface)
		return -2;

	png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, 0, 0, 0);
	if (!png_ptr)
	{
		eDebug("[ePNG] couldn't allocate write struct");
		return -2;
	}
	png_infop info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr)
	{
		eDebug("[ePNG] failed to allocate info struct");
		png_destroy_write_struct(&png_ptr, 0);
		return -3;
	}

	png_set_IHDR(png_ptr, info_ptr, surface->x, surface->y, surface->bpp/surface->bypp,
		PNG_COLOR_TYPE_RGB_ALPHA,
		PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);

	if (setjmp(png_jmpbuf(png_ptr)))
	{
		eDebug("[ePNG] png setjump failed or activated");
		png_destroy_write_struct(&png_ptr, &info_ptr);
		return -4;
	}
	png_init_io(png_ptr, fp);
	png_set_filter(png_ptr, 0, PNG_FILTER_NONE|PNG_FILTER_SUB|PNG_FILTER_PAETH);
	png_set_compression_level(png_ptr, Z_BEST_COMPRESSION);

	png_write_info(png_ptr, info_ptr);
	png_set_packing(png_ptr);

	png_byte *row_pointer;
	png_byte *cr = new png_byte[surface->y * surface->stride];
	if (cr == NULL)
	{
		eDebug("[ePNG] failed to allocate memory image");
		return -5;
	}
	for (int i = 0; i < surface->y; ++i)
	{
		row_pointer = ((png_byte*)surface->data) + i * surface->stride;
		if (surface->bypp == 4)
		{
			memcpy(cr, row_pointer, surface->stride);
			for (int j = 0; j < surface->stride; j += 4)
			{
				unsigned char tmp = cr[j];
				cr[j] = cr[j+2];
				cr[j+2] = tmp;
			}
			png_write_row(png_ptr, cr);
		}
		else
			png_write_row(png_ptr, row_pointer);
	}
	delete [] cr;

	png_write_end(png_ptr, info_ptr);
	png_destroy_write_struct(&png_ptr, &info_ptr);
	return 0;
}

int loadSVG(ePtr<gPixmap> &result, const char *filename, int cached, int width, int height, float scale, int keepAspect, int align)
{
	result = nullptr;
	int size = 0;

	if (height > 0)
		size = height;
	else if (scale > 0)
		size = (int)(scale * 10);

	char cachefile[strlen(filename) + 10];
	sprintf(cachefile, "%s%d", filename, size);

	// See PixmapCache::Get()'s comment: `filename` (the real, on-disk path)
	// must be passed for the staleness stat() to actually work - `cachefile`
	// is only the lookup key, distinguishing this size/scale's rendering of
	// this SVG from any other cached for the same file.
	if (cached && (result = PixmapCache::Get(filename, cachefile)))
		return 0;

	NSVGimage *image = nullptr;
	NSVGrasterizer *rast = nullptr;
	double xscale = 1.0;
	double yscale = 1.0;
	double tx = 0.0;
	double ty = 0.0;

	image = nsvgParseFromFile(filename, "px", 96.0);
	if (image == nullptr)
		return 0;

	rast = nsvgCreateRasterizer();
	if (rast == nullptr)
	{
		nsvgDelete(image);
		return 0;
	}

	if (width > 0 && height > 0 && keepAspect) {
		double sourceWidth = image->width;
		double sourceHeight = image->height;
		double widthScale = 0, heightScale = 0;
		if (sourceWidth > 0)
			widthScale = (double)width / sourceWidth;
		if (sourceHeight > 0)
			heightScale = (double)height / sourceHeight;

		double scale = std::min(widthScale, heightScale);
		yscale = scale;
		xscale = scale;
		int new_width = (int)(image->width * xscale);
		int new_height = (int)(image->height * scale);
		if (align == 2) tx = width - new_width; // Right alignment
		else if (align == 4) tx = (int)(((double)(width - new_width))/2); // Center alignment
		ty = (int)(((double)(height - new_height))/2);
	} else {
		if (height > 0)
			yscale = ((double) height) / image->height;

		if (width > 0)
		{
			xscale = ((double) width) / image->width;
			if (height <= 0)
			{
				yscale = xscale;
				height = (int)(image->height * yscale);
			}
		}
		else if (height > 0)
		{
			xscale = yscale;
			width = (int)(image->width * xscale);
		}
		else if (scale > 0)
		{
			xscale = (double) scale;
			yscale = (double) scale;
			width = (int)(image->width * scale);
			height = (int)(image->height * scale);
		}
		else
		{
			width = (int)image->width;
			height = (int)image->height;
		}
	}

	result = new gPixmap(width, height, 32, cached ? PixmapCache::PixmapDisposed : NULL, -1);
	if (result == nullptr)
	{
		nsvgDeleteRasterizer(rast);
		nsvgDelete(image);
		return 0;
	}

	eDebug("[ePNG] loadSVG %s %dx%d from %dx%d", filename, width, height, (int)image->width, (int)image->height);
	// Rasterizes SVG image, returns RGBA image (non-premultiplied alpha)
	nsvgRasterizeFull(rast, image, tx, ty, xscale, yscale, (unsigned char*)result->surface->data, width, height, width * 4, 1);

	if (cached)
		PixmapCache::Set(filename, result, cachefile);

	nsvgDeleteRasterizer(rast);
	nsvgDelete(image);

	return 0;
}

// Thread-safe half of loadSVG(filename, width): parse + rasterise into a plain RGBA buffer, touching neither gPixmap nor
// PixmapCache (neither is thread-safe). Same scaling as loadSVG with only a width given. Used by the picon read-ahead worker.
bool svgRasterizeToBuffer(const char *filename, int width, std::vector<unsigned char> &buf, int &w, int &h)
{
	if (width <= 0)
		return false;
	NSVGimage *image = nsvgParseFromFile(filename, "px", 96.0);
	if (image == nullptr)
		return false;
	NSVGrasterizer *rast = nsvgCreateRasterizer();
	if (rast == nullptr || image->width <= 0)
	{
		if (rast)
			nsvgDeleteRasterizer(rast);
		nsvgDelete(image);
		return false;
	}
	const double xscale = (double)width / image->width;
	w = width;
	h = (int)(image->height * xscale);
	if (h <= 0)
	{
		nsvgDeleteRasterizer(rast);
		nsvgDelete(image);
		return false;
	}
	buf.assign((size_t)w * h * 4, 0);
	nsvgRasterizeFull(rast, image, 0.0, 0.0, xscale, xscale, buf.data(), w, h, w * 4, 1);
	nsvgDeleteRasterizer(rast);
	nsvgDelete(image);
	return true;
}

// Main-thread half: wrap a buffer from svgRasterizeToBuffer() in a gPixmap registered in PixmapCache under the key loadSVG()
// would use, so the following loadImage(..., width) is a cache hit. The caller must keep the returned pixmap alive (the cache
// only holds it weakly).
ePtr<gPixmap> svgBufferToCachedPixmap(const char *filename, const std::vector<unsigned char> &buf, int w, int h)
{
	char cachefile[strlen(filename) + 10];
	sprintf(cachefile, "%s%d", filename, 0);
	ePtr<gPixmap> result;
	if ((result = PixmapCache::Get(filename, cachefile))) // the paint path was faster and loaded it synchronously
		return result;
	result = new gPixmap(w, h, 32, PixmapCache::PixmapDisposed, -1);
	if (result == nullptr || !result->surface)
		return nullptr;
	for (int y = 0; y < h; ++y)
		memcpy((unsigned char*)result->surface->data + (size_t)y * result->surface->stride, buf.data() + (size_t)y * w * 4, (size_t)w * 4);
	PixmapCache::Set(filename, result, cachefile);
	return result;
}

int loadWEBP(ePtr<gPixmap> &result, const char *filename, int cached)
{
	if (cached && (result = PixmapCache::Get(filename)))
		return 0;

	result = 0;
	CFile infile(filename, "rb");
	if (!infile)
		return -1;
	std::vector<uint8_t> data;
	uint8_t chunk[16384];
	size_t n;
	while ((n = fread(chunk, 1, sizeof(chunk), infile)) > 0)
		data.insert(data.end(), chunk, chunk + n);

	WebPBitstreamFeatures features;
	if (WebPGetFeatures(data.data(), data.size(), &features) != VP8_STATUS_OK || features.width <= 0 || features.height <= 0)
	{
		eWarning("[loadWEBP] not a valid WebP image %s", filename);
		return -1;
	}
	if (features.has_animation)
	{
		eWarning("[loadWEBP] animated WebP is not supported %s", filename);
		return -1;
	}

	// WebP files are mostly posters and photos, so the same accel rule as loadJPG()
#ifdef HAVE_EGL
	int webp_accel = gPixmap::accelNever;
#else
	int webp_accel = gPixmap::accelAuto;
#endif
	ePtr<gPixmap> pixmap = new gPixmap(features.width, features.height, 32, cached ? PixmapCache::PixmapDisposed : NULL, webp_accel);
	gUnmanagedSurface *surface = pixmap->surface;
	// straight into the surface, which is B, G, R, A in memory like loadJPG() writes it
	if (!WebPDecodeBGRAInto(data.data(), data.size(), (uint8_t *)surface->data, (size_t)surface->stride * surface->y, surface->stride))
	{
		eWarning("[loadWEBP] decode failed %s", filename);
		return -1;
	}
	surface->transparent = features.has_alpha;
	result = pixmap;

	if (cached)
		PixmapCache::Set(filename, result);
	return 0;
}

int loadImage(ePtr<gPixmap> &result, const char *filename, int accel, int width, int height, int cached, float scale, int keepAspect, int align)
{
	if (endsWith(filename, ".png"))
		return loadPNG(result, filename, accel, cached == -1 ? 1 : cached);
	else if (endsWith(filename, ".svg"))
		return loadSVG(result, filename, cached == -1 ? 1 : cached, width, height, scale, keepAspect, align);
	else if (endsWith(filename, ".jpg"))
		return loadJPG(result, filename, cached == -1 ? 0 : cached);
	else if (endsWith(filename, ".webp"))
		return loadWEBP(result, filename, cached == -1 ? 0 : cached);
	return 0;
}

int savePNG(const char *filename, gPixmap *pixmap)
{
	int result;
	{
		eDebug("[ePNG] saving to %s",filename);
		CFile fp(filename, "wb");
		if (!fp)
			return -1;
		result = savePNGto(fp, pixmap);
	}
	if (result != 0)
		::unlink(filename);
	return result;
}

/*
 * Copyright (c) 2014, Intel Corporation
 * All rights reserved.
 *
 * Authors:  Jeremy Compostella <jeremy.compostella@intel.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *    * Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *    * Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *    * Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer
 *      in the documentation and/or other materials provided with the
 *      distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 */

#include <efi.h>
#include <efilib.h>
#include <lib.h>
#include <ui.h>
#include <upng.h>

#include "res/img_res.h"

ui_image_t *ui_image_get(const char *name)
{
	unsigned int i;
	EFI_STATUS ret;
	ui_image_t *img = NULL;

	for (i = 0 ; i < ARRAY_SIZE(ui_images) ; i++)
		if (!strcmp((CHAR8 *)ui_images[i].name, (CHAR8 *)name))
			break;
	if (i == ARRAY_SIZE(ui_images))
		return NULL;

	img = &ui_images[i];
	if (!img->blt) {
		ret = upng_load(img->data, img->size,
				&img->blt, &img->width, &img->height);
		if (EFI_ERROR(ret))
			efi_perror(ret, L"Failed to load image %s",
				   name);
	}

	return img->blt ? img : NULL;
}

EFI_STATUS ui_image_draw(ui_image_t *image, UINTN x, UINTN y)
{
	EFI_STATUS ret;

	ret = ui_draw_blt(image->blt, x, y, image->width, image->height);
	if (EFI_ERROR(ret))
		efi_perror(ret, L"Failed to display image %a", image->name);

	return ret;
}

EFI_STATUS ui_image_draw_scale(ui_image_t *image, UINTN x, UINTN y, UINTN width, UINTN height)
{
	EFI_STATUS ret = EFI_SUCCESS;
	ui_image_t to_draw;
	UINTN new_width, new_height;

	ui_get_scaled_dimension(image->width, image->height,
				width, height, &new_width, &new_height);

	if (new_width == image->width && new_height == image->height)
		return ui_image_draw(image, x, y);

	ret = memcpy_s(&to_draw, sizeof(to_draw), image, sizeof(to_draw));
	if (EFI_ERROR(ret))
		goto out;
	to_draw.blt = AllocatePool(ui_get_blt_size(new_width, new_height));
	if (!to_draw.blt) {
		ret = EFI_OUT_OF_RESOURCES;
		efi_perror(ret, L"Failed to allocate buffer");
		goto out;
	}

	to_draw.width = new_width;
	to_draw.height = new_height;

	ui_bilinear_scale((unsigned char *)image->blt,
			  (unsigned char *)to_draw.blt,
			  image->width, image->height,
			  to_draw.width, to_draw.height,
			  sizeof(EFI_GRAPHICS_OUTPUT_BLT_PIXEL));

	ret = ui_image_draw(&to_draw, x, y);

out:
	if (to_draw.blt)
		FreePool(to_draw.blt);
	return ret;
}

/*
 * Firmware-provided boot logo support.
 *
 * Windows (and some Linux distributions) keep showing the OEM logo that the
 * firmware displayed during POST.  On UEFI systems that logo is described by
 * the ACPI BGRT table: a BMP image stored in firmware memory.  Read that image
 * first so every board automatically shows its own vendor logo.  If the
 * firmware does not provide a usable BGRT image, fall back to a brand-specific
 * embedded logo selected from SMBIOS.
 */

#include "acpi.h"
#include "smbios.h"

#define BMP_TYPE              0x4D42
#define BMP_BI_RGB            0
#define BMP_MAX_DIMENSION     4096
#define BMP_MAX_IMAGE_SIZE    (64 * 1024 * 1024)

typedef struct __attribute__((packed)) {
	UINT16 type;
	UINT32 size;
	UINT16 reserved1;
	UINT16 reserved2;
	UINT32 off_bits;
} bmp_file_header_t;

typedef struct __attribute__((packed)) {
	UINT32 size;
	INT32 width;
	INT32 height;
	UINT16 planes;
	UINT16 bit_count;
	UINT32 compression;
	UINT32 size_image;
	INT32 x_pels_per_meter;
	INT32 y_pels_per_meter;
	UINT32 clr_used;
	UINT32 clr_important;
} bmp_info_header_t;

static BOOLEAN vendor_str_has_prefix_ci(const char *str, const char *prefix)
{
	if (!str || !prefix)
		return FALSE;

	while (*prefix) {
		char a = *str++;
		char b = *prefix++;

		if (a >= 'A' && a <= 'Z')
			a += 'a' - 'A';
		if (b >= 'A' && b <= 'Z')
			b += 'a' - 'A';
		if (a != b || !a)
			return FALSE;
	}

	return TRUE;
}

static EFI_STATUS bmp_to_blt(const UINT8 *bmp, UINT32 orientation,
			     EFI_GRAPHICS_OUTPUT_BLT_PIXEL **blt_out,
			     UINTN *width_out, UINTN *height_out)
{
	const bmp_file_header_t *fh;
	const bmp_info_header_t *ih;
	const UINT8 *pixels;
	const UINT8 *palette = NULL;
	EFI_GRAPHICS_OUTPUT_BLT_PIXEL *src = NULL;
	EFI_GRAPHICS_OUTPUT_BLT_PIXEL *rotated = NULL;
	EFI_STATUS ret = EFI_UNSUPPORTED;
	UINT64 header_end, row_bits, stride, image_size, alloc_size;
	UINT32 width, height, bpp, palette_count = 0;
	UINT32 x, y;
	BOOLEAN top_down, use_alpha = FALSE;

	if (!bmp || !blt_out || !width_out || !height_out)
		return EFI_INVALID_PARAMETER;

	fh = (const bmp_file_header_t *)bmp;
	if (fh->type != BMP_TYPE)
		return EFI_UNSUPPORTED;

	ih = (const bmp_info_header_t *)(bmp + sizeof(*fh));
	if (ih->size < sizeof(*ih) || ih->planes != 1)
		return EFI_UNSUPPORTED;
	if (ih->width <= 0 || ih->height == 0)
		return EFI_UNSUPPORTED;

	width = (UINT32)ih->width;
	if (ih->height < 0) {
		if (ih->height == (-2147483647 - 1))
			return EFI_UNSUPPORTED;
		height = (UINT32)(-ih->height);
		top_down = TRUE;
	} else {
		height = (UINT32)ih->height;
		top_down = FALSE;
	}

	if (width > BMP_MAX_DIMENSION || height > BMP_MAX_DIMENSION)
		return EFI_UNSUPPORTED;

	bpp = ih->bit_count;
	if (bpp != 8 && bpp != 24 && bpp != 32)
		return EFI_UNSUPPORTED;
	if (ih->compression != BMP_BI_RGB)
		return EFI_UNSUPPORTED;

	header_end = sizeof(*fh) + ih->size;
	if ((UINT64)fh->off_bits < header_end)
		return EFI_UNSUPPORTED;

	if (bpp == 8) {
		palette_count = ih->clr_used ? ih->clr_used : 256;
		if (palette_count > 256)
			return EFI_UNSUPPORTED;
		if ((UINT64)fh->off_bits <
		    header_end + (UINT64)palette_count * 4)
			return EFI_UNSUPPORTED;
		palette = bmp + header_end;
	}

	row_bits = (UINT64)width * bpp;
	stride = ((row_bits + 31) / 32) * 4;
	image_size = stride * height;
	if (image_size > BMP_MAX_IMAGE_SIZE)
		return EFI_UNSUPPORTED;
	if (fh->size && (UINT64)fh->off_bits + image_size > fh->size)
		return EFI_UNSUPPORTED;

	pixels = bmp + fh->off_bits;

	if (bpp == 32) {
		BOOLEAN seen_nonzero = FALSE;
		BOOLEAN seen_transparent = FALSE;

		for (y = 0; y < height; y++) {
			UINT32 src_y = top_down ? y : (height - 1 - y);
			const UINT8 *row = pixels + (UINT64)src_y * stride;

			for (x = 0; x < width; x++) {
				UINT8 a = row[(UINT64)x * 4 + 3];

				if (a)
					seen_nonzero = TRUE;
				if (a != 255)
					seen_transparent = TRUE;
			}
		}
		use_alpha = seen_nonzero && seen_transparent;
	}

	alloc_size = ui_get_blt_size(width, height);
	if (!alloc_size || alloc_size > (UINT64)(UINTN)~0)
		return EFI_OUT_OF_RESOURCES;

	src = AllocateZeroPool((UINTN)alloc_size);
	if (!src)
		return EFI_OUT_OF_RESOURCES;

	for (y = 0; y < height; y++) {
		UINT32 src_y = top_down ? y : (height - 1 - y);
		const UINT8 *row = pixels + (UINT64)src_y * stride;

		for (x = 0; x < width; x++) {
			UINT8 b, g, r, a = 255;

			if (bpp == 24) {
				const UINT8 *p = row + (UINT64)x * 3;

				b = p[0];
				g = p[1];
				r = p[2];
			} else if (bpp == 32) {
				const UINT8 *p = row + (UINT64)x * 4;

				b = p[0];
				g = p[1];
				r = p[2];
				a = p[3];
			} else {
				UINT8 idx = row[x];

				if (idx >= palette_count)
					idx = 0;
				b = palette[(UINT64)idx * 4 + 0];
				g = palette[(UINT64)idx * 4 + 1];
				r = palette[(UINT64)idx * 4 + 2];
			}

			if (use_alpha) {
				b = (UINT8)(((UINT32)b * a + 127) / 255);
				g = (UINT8)(((UINT32)g * a + 127) / 255);
				r = (UINT8)(((UINT32)r * a + 127) / 255);
			}

			src[(UINTN)y * width + x].Blue = b;
			src[(UINTN)y * width + x].Green = g;
			src[(UINTN)y * width + x].Red = r;
			src[(UINTN)y * width + x].Reserved = 0;
		}
	}

	orientation &= 3;
	if (orientation) {
		UINTN new_width = (orientation & 1) ? height : width;
		UINTN new_height = (orientation & 1) ? width : height;
		UINT64 rotated_size = ui_get_blt_size(new_width, new_height);

		if (!rotated_size || rotated_size > (UINT64)(UINTN)~0) {
			ret = EFI_OUT_OF_RESOURCES;
			goto out;
		}
		rotated = AllocateZeroPool((UINTN)rotated_size);
		if (!rotated) {
			ret = EFI_OUT_OF_RESOURCES;
			goto out;
		}

		for (y = 0; y < height; y++) {
			for (x = 0; x < width; x++) {
				UINTN dx, dy;

				switch (orientation) {
				case 1:
					dx = height - 1 - y;
					dy = x;
					break;
				case 2:
					dx = width - 1 - x;
					dy = height - 1 - y;
					break;
				case 3:
					dx = y;
					dy = width - 1 - x;
					break;
				default:
					dx = x;
					dy = y;
					break;
				}
				rotated[dy * new_width + dx] =
					src[(UINTN)y * width + x];
			}
		}

		FreePool(src);
		src = rotated;
		rotated = NULL;
		width = (UINT32)new_width;
		height = (UINT32)new_height;
	}

	*blt_out = src;
	*width_out = width;
	*height_out = height;
	src = NULL;
	ret = EFI_SUCCESS;

out:
	if (rotated)
		FreePool(rotated);
	if (src)
		FreePool(src);
	return ret;
}

static EFI_STATUS bgrt_load_image(ui_image_t *image)
{
	struct BGRT_TABLE *bgrt = NULL;
	EFI_GRAPHICS_OUTPUT_BLT_PIXEL *blt = NULL;
	UINTN width = 0, height = 0;
	EFI_STATUS ret;

	ret = get_acpi_table((const CHAR8 *)"BGRT", (VOID **)&bgrt);
	if (EFI_ERROR(ret)) {
		debug(L"BGRT: table not available (%r)", ret);
		return ret;
	}

	if (!bgrt || bgrt->header.length < sizeof(*bgrt)) {
		error(L"BGRT: table is too short");
		return EFI_COMPROMISED_DATA;
	}
	if (bgrt->version < 1) {
		error(L"BGRT: unsupported version %d", bgrt->version);
		return EFI_UNSUPPORTED;
	}
	if (bgrt->image_type != 0) {
		error(L"BGRT: unsupported image type %d", bgrt->image_type);
		return EFI_UNSUPPORTED;
	}
	if (!bgrt->image_address) {
		debug(L"BGRT: no image address");
		return EFI_NOT_FOUND;
	}
	if (bgrt->image_address > (UINT64)(UINTN)~0) {
		error(L"BGRT: image address is not addressable");
		return EFI_UNSUPPORTED;
	}

	debug(L"BGRT: status=0x%02x orientation=%d offset=%dx%d",
	      bgrt->status, (bgrt->status >> 1) & 3,
	      bgrt->image_offset_x, bgrt->image_offset_y);

	ret = bmp_to_blt((const UINT8 *)(UINTN)bgrt->image_address,
			 (bgrt->status >> 1) & 3, &blt, &width, &height);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"BGRT: failed to decode firmware logo");
		return ret;
	}

	image->name = "BGRT";
	image->data = NULL;
	image->blt = blt;
	image->width = width;
	image->height = height;

	debug(L"BGRT: using firmware logo %dx%d", width, height);
	return EFI_SUCCESS;
}

static const char *vendor_fallback_image_name(void)
{
	char *vendor;

	vendor = SMBIOS_GET_STRING(1, Manufacturer);
	if (!vendor || vendor_str_has_prefix_ci(vendor, "n/a") ||
	    vendor_str_has_prefix_ci(vendor, "to be filled"))
		vendor = SMBIOS_GET_STRING(2, Manufacturer);

	if (vendor) {
		if (vendor_str_has_prefix_ci(vendor, "hp") ||
		    vendor_str_has_prefix_ci(vendor, "hewlett"))
			return "splash_hp";
		if (vendor_str_has_prefix_ci(vendor, "dell"))
			return "splash_dell";
		if (vendor_str_has_prefix_ci(vendor, "lenovo"))
			return "splash_lenovo";
	}

	return "splash_generic";
}

ui_image_t *ui_vendor_image_get(void)
{
	static ui_image_t bgrt_image;
	static BOOLEAN bgrt_tried;
	static EFI_STATUS bgrt_ret;
	const char *name;
	ui_image_t *img;

	if (!bgrt_tried) {
		bgrt_tried = TRUE;
		bgrt_ret = bgrt_load_image(&bgrt_image);
		if (EFI_ERROR(bgrt_ret) && bgrt_ret != EFI_NOT_FOUND)
			debug(L"BGRT logo unavailable (%r), using SMBIOS fallback",
			      bgrt_ret);
	}

	if (bgrt_image.blt)
		return &bgrt_image;

	name = vendor_fallback_image_name();
	img = ui_image_get(name);
	if (!img && strcmp(name, "splash_generic"))
		img = ui_image_get("splash_generic");

	return img;
}

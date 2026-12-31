/*
 * Copyright (c) 2026, Zendroid
 * All rights reserved.
 *
 * Zendroid 16 installer V2: candidate disks, free regions, template,
 * installation plan and session state.
 *
 * This file is only compiled into the installer EFI application.
 */

#include <efi.h>
#include <efilib.h>
#include <lib.h>
#include <log.h>
#include <storage.h>
#include <uefi_utils.h>
#include <text_parser.h>
#include <sparse_format.h>

#include "protocol.h"
#include "gpt.h"
#include "gpt_bin.h"
#include "installer_plan.h"

static struct installer_disk scan_disks[INSTALLER_MAX_DISKS];
static UINTN scan_disk_nb;

static BOOLEAN same_full_path(EFI_DEVICE_PATH *a, EFI_DEVICE_PATH *b)
{
	UINTN len_a, len_b;

	if (!a || !b)
		return FALSE;

	len_a = DevicePathSize(a);
	len_b = DevicePathSize(b);

	if (len_a != len_b)
		return FALSE;

	return CompareMem(a, b, len_a) == 0;
}

static void disk_release(struct installer_disk *disk)
{
	if (disk->path)
		FreePool(disk->path);
	if (disk->entries)
		FreePool(disk->entries);

	memset_s(disk, sizeof(*disk), 0, sizeof(*disk));
}

void installer_disks_free(void)
{
	UINTN i;

	for (i = 0; i < scan_disk_nb; i++)
		disk_release(&scan_disks[i]);

	scan_disk_nb = 0;
}

UINTN installer_disk_count(void)
{
	return scan_disk_nb;
}

struct installer_disk *installer_disk_get(UINTN index)
{
	if (index >= scan_disk_nb)
		return NULL;

	return &scan_disks[index];
}

struct installer_disk *installer_disks(void)
{
	return scan_disks;
}

/*
 * Enumerate every whole NVMe disk, excluding the installation media.  The
 * generic identify_boot_device() is deliberately not used: it picks one disk
 * on its own.
 */
EFI_STATUS installer_scan_disks(EFI_HANDLE source_handle)
{
	EFI_STATUS ret;
	EFI_HANDLE *handles = NULL;
	UINTN nb_handle = 0, i, j;
	EFI_DEVICE_PATH *path, *source_path = NULL;

	installer_disks_free();

	if (source_handle)
		source_path = DevicePathFromHandle(source_handle);

	ret = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol,
				&BlockIoProtocol, NULL, &nb_handle, &handles);
	if (EFI_ERROR(ret))
		return ret;

	for (i = 0; i < nb_handle && scan_disk_nb < INSTALLER_MAX_DISKS; i++) {
		EFI_BLOCK_IO *bio = NULL;
		EFI_DISK_IO *dio = NULL;
		struct installer_disk *disk;
		UINT32 nsid = 0;
		UINT64 blocks;

		path = DevicePathFromHandle(handles[i]);
		if (!path)
			continue;

		/* Never offer the device we are running from. */
		if (source_path && is_same_device(path, source_path))
			continue;

		if (!installer_is_nvme(path))
			continue;

		ret = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i],
					&BlockIoProtocol, (VOID **)&bio);
		if (EFI_ERROR(ret) || !bio || !bio->Media)
			continue;

		/* Only whole, writable disks with media present. */
		if (bio->Media->LogicalPartition || bio->Media->ReadOnly ||
		    !bio->Media->MediaPresent || !bio->Media->BlockSize)
			continue;

		ret = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i],
					&DiskIoProtocol, (VOID **)&dio);
		if (EFI_ERROR(ret) || !dio)
			continue;

		if (EFI_ERROR(nvme_get_namespace_id(path, &nsid)))
			continue;

		/* De-duplicate on the full device path and the namespace. */
		for (j = 0; j < scan_disk_nb; j++)
			if (scan_disks[j].nsid == nsid &&
			    same_full_path(path, scan_disks[j].path))
				break;
		if (j < scan_disk_nb)
			continue;

		blocks = (UINT64)bio->Media->LastBlock + 1;
		if (blocks > (~(UINT64)0) / bio->Media->BlockSize)
			continue;

		disk = &scan_disks[scan_disk_nb];
		memset_s(disk, sizeof(*disk), 0, sizeof(*disk));

		disk->path = DuplicateDevicePath(path);
		if (!disk->path) {
			ret = EFI_OUT_OF_RESOURCES;
			goto out;
		}

		disk->handle = handles[i];
		disk->bio = bio;
		disk->dio = dio;
		disk->media_id = bio->Media->MediaId;
		disk->block_size = bio->Media->BlockSize;
		disk->last_block = bio->Media->LastBlock;
		disk->nsid = nsid;
		disk->capacity_bytes = blocks * bio->Media->BlockSize;

		/* Best effort: the model and the serial are only used to help
		   the user tell two identical disks apart. */
		nvme_get_disk_info(path, disk->model, sizeof(disk->model),
				  disk->serial, sizeof(disk->serial));

		scan_disk_nb++;
	}

	ret = EFI_SUCCESS;

out:
	FreePool(handles);

	return ret;
}

/*
 * A disk without any GPT is only usable for a whole-disk install, and only
 * when it can be told apart from a damaged table.
 */
static EFI_STATUS classify_non_gpt_disk(struct installer_disk *disk)
{
	EFI_STATUS ret;
	UINT8 *mbr;
	UINTN i;
	BOOLEAN has_protective = FALSE;

	mbr = AllocateZeroPool(disk->block_size);
	if (!mbr)
		return EFI_OUT_OF_RESOURCES;

	ret = uefi_call_wrapper(disk->dio->ReadDisk, 5, disk->dio,
				disk->media_id, 0, disk->block_size, mbr);
	if (EFI_ERROR(ret)) {
		FreePool(mbr);
		return ret;
	}

	if (mbr[510] == 0x55 && mbr[511] == 0xAA) {
		for (i = 0; i < 4; i++)
			if (mbr[446 + i * 16 + 4] == 0xEE)
				has_protective = TRUE;
	}

	FreePool(mbr);

	/* A protective MBR without a usable GPT cannot be told apart from a
	   damaged table: refuse it. */
	if (has_protective)
		return EFI_COMPROMISED_DATA;

	return EFI_SUCCESS;
}

void installer_disk_free_gpt(struct installer_disk *disk)
{
	if (!disk)
		return;

	if (disk->entries) {
		FreePool(disk->entries);
		disk->entries = NULL;
	}

	disk->gpt_loaded = FALSE;
	disk->nb_entries = 0;
	memset_s(&disk->hdr, sizeof(disk->hdr), 0, sizeof(disk->hdr));
}

/*
 * Strictly read and validate the GPT of one already identified disk.
 */
EFI_STATUS installer_disk_load_gpt(struct installer_disk *disk)
{
	EFI_STATUS ret;
	UINTN nb = 0;

	if (!disk || !disk->handle)
		return EFI_INVALID_PARAMETER;

	installer_disk_free_gpt(disk);

	ret = gpt_installer_bind(disk->handle);
	if (ret == EFI_NOT_FOUND) {
		/* No GPT at all: blank disk or legacy MBR. */
		gpt_installer_unbind();

		ret = classify_non_gpt_disk(disk);
		if (EFI_ERROR(ret))
			return ret;

		disk->gpt_loaded = FALSE;
		disk->nb_entries = 0;

		return EFI_SUCCESS;
	}

	if (EFI_ERROR(ret)) {
		gpt_installer_unbind();
		return ret;
	}

	disk->entries = AllocateZeroPool(GPT_ENTRIES * sizeof(struct gpt_partition));
	if (!disk->entries) {
		gpt_installer_unbind();
		return EFI_OUT_OF_RESOURCES;
	}

	ret = gpt_installer_snapshot(&disk->hdr, disk->entries, GPT_ENTRIES, &nb);
	if (EFI_ERROR(ret)) {
		installer_disk_free_gpt(disk);
		gpt_installer_unbind();
		return ret;
	}

	disk->nb_entries = nb;
	disk->gpt_loaded = TRUE;

	return EFI_SUCCESS;
}

struct used_range {
	UINT64 start;
	UINT64 end;	/* exclusive */
};

static int used_range_cmp(const void *a, const void *b)
{
	const struct used_range *ra = a;
	const struct used_range *rb = b;

	if (ra->start < rb->start)
		return -1;
	if (ra->start > rb->start)
		return 1;

	return 0;
}

/*
 * Scan every contiguous free range of the disk.  Unnamed partitions are
 * taken into account, and any inconsistency is reported instead of being
 * silently downgraded to an empty disk.
 */
EFI_STATUS installer_scan_regions(struct installer_disk *disk,
				  struct installer_region *regions,
				  UINTN *region_nb)
{
	EFI_STATUS ret = EFI_SUCCESS;
	struct used_range *used = NULL;
	UINTN i, used_nb = 0, nb = 0;
	UINT64 cursor, limit, blocks, bytes;

	if (!disk || !regions || !region_nb)
		return EFI_INVALID_PARAMETER;

	*region_nb = 0;

	if (!disk->gpt_loaded || !disk->entries)
		return EFI_NOT_READY;

	used = AllocateZeroPool(disk->nb_entries * sizeof(*used));
	if (!used)
		return EFI_OUT_OF_RESOURCES;

	limit = disk->hdr.last_usable_lba + 1;

	for (i = 0; i < disk->nb_entries; i++) {
		struct gpt_partition *part = &disk->entries[i];

		if (!CompareGuid(&part->type, &NullGuid))
			continue;

		if (part->ending_lba < part->starting_lba) {
			ret = EFI_COMPROMISED_DATA;
			goto out;
		}

		used[used_nb].start = part->starting_lba;
		used[used_nb].end = part->ending_lba + 1;
		used_nb++;
	}

	qsort(used, used_nb, sizeof(*used), used_range_cmp);

	cursor = disk->hdr.first_usable_lba;

	for (i = 0; i < used_nb; i++) {
		if (used[i].start < cursor || used[i].end <= used[i].start ||
		    used[i].end > limit) {
			ret = EFI_COMPROMISED_DATA;
			goto out;
		}

		if (cursor < used[i].start && nb < INSTALLER_MAX_REGIONS) {
			blocks = used[i].start - cursor;
			bytes = blocks * disk->block_size;

			regions[nb].start_lba = cursor;
			regions[nb].end_lba = used[i].start;
			regions[nb].bytes = bytes;
			regions[nb].eligible =
				bytes > INSTALLER_MIN_REGION_BYTES;
			nb++;
		}

		cursor = used[i].end;
	}

	if (cursor < limit && nb < INSTALLER_MAX_REGIONS) {
		blocks = limit - cursor;
		bytes = blocks * disk->block_size;

		regions[nb].start_lba = cursor;
		regions[nb].end_lba = limit;
		regions[nb].bytes = bytes;
		regions[nb].eligible = bytes > INSTALLER_MIN_REGION_BYTES;
		nb++;
	}

	*region_nb = nb;

out:
	FreePool(used);

	return ret;
}

EFI_STATUS installer_load_template(EFI_FILE_IO_INTERFACE *io,
				   struct gpt_bin_part *parts, UINTN *part_nb,
				   UINT64 *fixed_mib)
{
	EFI_STATUS ret;
	VOID *data = NULL;
	UINTN size = 0, i, j;
	struct gpt_bin_header *hdr;
	struct gpt_bin_part *src;
	UINT64 fixed = 0;
	BOOLEAN have_data = FALSE;

	if (!io || !parts || !part_nb || !fixed_mib)
		return EFI_INVALID_PARAMETER;

	ret = uefi_read_file(io, INSTALLER_TEMPLATE_FILE, &data, &size);
	if (EFI_ERROR(ret))
		return ret;

	if (size < sizeof(*hdr)) {
		ret = EFI_INVALID_PARAMETER;
		goto out;
	}

	hdr = data;

	if (hdr->magic != GPT_BIN_MAGIC || !hdr->npart ||
	    hdr->npart > INSTALLER_MAX_TEMPLATE) {
		ret = EFI_INVALID_PARAMETER;
		goto out;
	}

	if (size != sizeof(*hdr) + (UINTN)hdr->npart * sizeof(struct gpt_bin_part)) {
		ret = EFI_INVALID_PARAMETER;
		goto out;
	}

	src = (struct gpt_bin_part *)((CHAR8 *)data + sizeof(*hdr));

	for (i = 0; i < hdr->npart; i++) {
		/* Labels are fixed-width on disk, but used as strings below. */
		for (j = 0; j < ARRAY_SIZE(src[i].label) && src[i].label[j]; j++)
			;
		if (!j || j == ARRAY_SIZE(src[i].label) ||
		    !CompareGuid(&src[i].type, &NullGuid)) {
			ret = EFI_INVALID_PARAMETER;
			goto out;
		}

		if (src[i].length == -1) {
			if (have_data ||
			    (StrCmp(src[i].label, L"userdata") &&
			     StrCmp(src[i].label, L"data"))) {
				ret = EFI_INVALID_PARAMETER;
				goto out;
			}
			have_data = TRUE;
		} else if (src[i].length <= 0) {
			ret = EFI_INVALID_PARAMETER;
			goto out;
		} else {
			fixed += (UINT64)src[i].length;
		}

		CopyMem(&parts[i], &src[i], sizeof(parts[i]));
	}

	if (!have_data) {
		ret = EFI_INVALID_PARAMETER;
		goto out;
	}

	*part_nb = hdr->npart;
	*fixed_mib = fixed;

out:
	FreePool(data);

	return ret;
}

void installer_plan_free(struct installer_plan *plan)
{
	if (!plan)
		return;

	installer_plan_guard_revoke(plan);
	disk_release(&plan->disk);
}

void installer_plan_reset(struct installer_plan *plan)
{
	UINT32 session;

	if (!plan)
		return;

	session = plan->session + 1;

	installer_plan_free(plan);

	memset_s(plan, sizeof(*plan), 0, sizeof(*plan));

	plan->session = session;
	plan->phase = INSTALLER_PHASE_IDLE;
}

EFI_STATUS installer_plan_attach_disk(struct installer_plan *plan,
				      struct installer_disk *disk)
{
	if (!plan || !disk || !disk->path)
		return EFI_INVALID_PARAMETER;

	disk_release(&plan->disk);

	plan->disk = *disk;
	plan->disk.path = NULL;
	plan->disk.entries = NULL;
	plan->disk.gpt_loaded = FALSE;
	plan->disk.nb_entries = 0;

	plan->disk.path = DuplicateDevicePath(disk->path);
	if (!plan->disk.path)
		return EFI_OUT_OF_RESOURCES;

	if (disk->gpt_loaded && disk->entries) {
		plan->disk.entries = AllocateZeroPool(disk->nb_entries *
						      sizeof(struct gpt_partition));
		if (!plan->disk.entries) {
			FreePool(plan->disk.path);
			plan->disk.path = NULL;
			return EFI_OUT_OF_RESOURCES;
		}

		CopyMem(plan->disk.entries, disk->entries,
			disk->nb_entries * sizeof(struct gpt_partition));
		CopyMem(&plan->disk.hdr, &disk->hdr, sizeof(disk->hdr));
		plan->disk.nb_entries = disk->nb_entries;
		plan->disk.gpt_loaded = TRUE;
	}

	return EFI_SUCCESS;
}

UINTN installer_plan_free_entries(const struct installer_plan *plan)
{
	UINTN i, nb = 0;

	if (!plan || !plan->disk.gpt_loaded || !plan->disk.entries)
		return 0;

	for (i = 0; i < plan->disk.nb_entries; i++)
		if (!CompareGuid(&plan->disk.entries[i].type, &NullGuid))
			nb++;

	return nb;
}

BOOLEAN installer_plan_disk_big_enough(const struct installer_plan *plan)
{
	if (!plan)
		return FALSE;

	return plan->disk.capacity_bytes >= INSTALLER_MIN_DISK_BYTES;
}

BOOLEAN installer_plan_has_eligible_region(const struct installer_plan *plan)
{
	UINTN i;

	if (!plan)
		return FALSE;

	for (i = 0; i < plan->region_nb; i++)
		if (plan->regions[i].eligible)
			return TRUE;

	return FALSE;
}

const CHAR16 *installer_plan_mode_string(const struct installer_plan *plan)
{
	if (!plan)
		return L"None";

	switch (plan->mode) {
	case INSTALLER_MODE_REGION:
		return L"Coexistence";
	case INSTALLER_MODE_WHOLE_DISK:
		return L"Whole disk";
	default:
		return L"None";
	}
}

static struct installer_new_part *find_new_part(struct installer_plan *plan,
						const CHAR16 *label)
{
	UINTN i;

	for (i = 0; i < plan->new_part_nb; i++)
		if (!StrCmp(plan->new_parts[i].label, label))
			return &plan->new_parts[i];

	return NULL;
}

/*
 * Build the expected layout inside [start, end).  The fixed partitions are
 * deducted first, the -1 entry takes whatever is left, whatever its
 * position in the template.
 */
static EFI_STATUS build_layout(struct installer_plan *plan, UINT64 start,
			       UINT64 end, enum installer_mode mode)
{
	UINT64 lba_per_mib, fixed_blocks, data_blocks, blocks, cursor;
	UINTN i;

	if (!plan->template_nb || plan->template_nb > ARRAY_SIZE(plan->template_parts) ||
	    plan->template_nb > ARRAY_SIZE(plan->new_parts))
		return EFI_NOT_READY;

	lba_per_mib = INSTALLER_MIB / plan->disk.block_size;
	if (!lba_per_mib)
		return EFI_UNSUPPORTED;

	if (end <= start)
		return EFI_INVALID_PARAMETER;

	fixed_blocks = plan->template_fixed_mib * lba_per_mib;
	if (fixed_blocks >= end - start)
		return EFI_INVALID_PARAMETER;

	data_blocks = (end - start) - fixed_blocks;

	cursor = start;

	for (i = 0; i < plan->template_nb; i++) {
		struct installer_new_part *part = &plan->new_parts[i];

		blocks = (plan->template_parts[i].length == -1) ? data_blocks :
			(UINT64)plan->template_parts[i].length * lba_per_mib;

		if (!blocks || blocks > end - cursor)
			return EFI_INVALID_PARAMETER;

		memset_s(part, sizeof(*part), 0, sizeof(*part));
		CopyMem(part->label, plan->template_parts[i].label,
			sizeof(part->label));
		CopyMem(&part->type, &plan->template_parts[i].type,
			sizeof(part->type));
		part->start_lba = cursor;
		part->end_lba = cursor + blocks;
		part->bytes = blocks * plan->disk.block_size;
		part->size_mib = blocks / lba_per_mib;

		cursor += blocks;
	}

	if (cursor != end)
		return EFI_INVALID_PARAMETER;

	plan->new_part_nb = plan->template_nb;
	plan->new_region_start_lba = start;
	plan->new_region_end_lba = end;
	plan->new_region_bytes = (end - start) * plan->disk.block_size;
	plan->userdata_mib = data_blocks / lba_per_mib;
	plan->mode = mode;

	return EFI_SUCCESS;
}

EFI_STATUS installer_plan_build_region(struct installer_plan *plan,
				       UINTN region_index)
{
	struct installer_region *region;
	UINT64 lba_per_mib, start, end;

	if (!plan || region_index >= plan->region_nb)
		return EFI_INVALID_PARAMETER;

	region = &plan->regions[region_index];

	if (!region->eligible)
		return EFI_INVALID_PARAMETER;

	lba_per_mib = INSTALLER_MIB / plan->disk.block_size;
	if (!lba_per_mib)
		return EFI_UNSUPPORTED;

	/* Align inside the region only: never borrow from a neighbour. */
	start = ALIGN(region->start_lba, lba_per_mib);
	end = ALIGN_DOWN(region->end_lba, lba_per_mib);

	if (start < region->start_lba || end > region->end_lba || end <= start)
		return EFI_INVALID_PARAMETER;

	plan->selected_region = region_index;

	return build_layout(plan, start, end, INSTALLER_MODE_REGION);
}

EFI_STATUS installer_plan_build_whole_disk(struct installer_plan *plan)
{
	UINT64 lba_per_mib, gpt_blocks, first_usable, last_usable;

	if (!plan)
		return EFI_INVALID_PARAMETER;

	lba_per_mib = INSTALLER_MIB / plan->disk.block_size;
	if (!lba_per_mib)
		return EFI_UNSUPPORTED;

	/* Same geometry as gpt_new(). */
	gpt_blocks = 1 + ((UINT64)GPT_ENTRIES * GPT_ENTRY_SIZE) /
		plan->disk.block_size;

	if (plan->disk.last_block <= gpt_blocks)
		return EFI_INVALID_PARAMETER;

	first_usable = lba_per_mib;
	last_usable = ALIGN_DOWN(plan->disk.last_block - gpt_blocks,
				 lba_per_mib) - 1;

	if (last_usable < first_usable)
		return EFI_INVALID_PARAMETER;

	return build_layout(plan, first_usable, last_usable + 1,
			    INSTALLER_MODE_WHOLE_DISK);
}

static EFI_STATUS verify_disk_identity(const struct installer_plan *plan)
{
	EFI_STATUS ret;
	EFI_DEVICE_PATH *path;
	EFI_BLOCK_IO *bio = NULL;
	UINT32 nsid = 0;

	path = DevicePathFromHandle(plan->disk.handle);
	if (!path || !same_full_path(path, plan->disk.path))
		return EFI_DEVICE_ERROR;

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, plan->disk.handle,
				&BlockIoProtocol, (VOID **)&bio);
	if (EFI_ERROR(ret) || !bio || !bio->Media)
		return EFI_DEVICE_ERROR;

	if (bio->Media->MediaId != plan->disk.media_id ||
	    bio->Media->BlockSize != plan->disk.block_size ||
	    bio->Media->LastBlock != plan->disk.last_block)
		return EFI_MEDIA_CHANGED;

	if (EFI_ERROR(nvme_get_namespace_id(path, &nsid)) ||
	    nsid != plan->disk.nsid)
		return EFI_DEVICE_ERROR;

	return EFI_SUCCESS;
}

static BOOLEAN label_conflict(const struct installer_plan *plan,
			      const CHAR16 *label)
{
	UINTN i, len;
	CHAR16 prefixed[GPT_NAME_LEN];

	len = StrLen(label);

	for (i = 0; i < plan->disk.nb_entries; i++) {
		struct gpt_partition *part = &plan->disk.entries[i];

		if (!CompareGuid(&part->type, &NullGuid))
			continue;

		if (!StrCmp(part->name, label))
			return TRUE;

		/* userdata and data are aliases of each other. */
		if (!StrCmp(label, L"userdata") && !StrCmp(part->name, L"data"))
			return TRUE;
		if (!StrCmp(label, L"data") && !StrCmp(part->name, L"userdata"))
			return TRUE;

		if (len + ARRAY_SIZE(L"android_") > ARRAY_SIZE(prefixed))
			continue;

		CopyMem(prefixed, L"android_", sizeof(L"android_") - sizeof(CHAR16));
		CopyMem(&prefixed[ARRAY_SIZE(L"android_") - 1], label,
			(len + 1) * sizeof(CHAR16));

		if (!StrCmp(part->name, prefixed))
			return TRUE;
	}

	return FALSE;
}

static EFI_STATUS verify_gpt_unchanged(const struct installer_plan *plan)
{
	EFI_STATUS ret;
	struct gpt_header hdr;
	struct gpt_partition *entries;
	UINTN nb = 0;

	if (!plan->disk.gpt_loaded || !plan->disk.entries)
		return EFI_NOT_READY;

	ret = gpt_installer_bind(plan->disk.handle);
	if (EFI_ERROR(ret))
		return ret;

	entries = AllocateZeroPool(GPT_ENTRIES * sizeof(struct gpt_partition));
	if (!entries)
		return EFI_OUT_OF_RESOURCES;

	ret = gpt_installer_snapshot(&hdr, entries, GPT_ENTRIES, &nb);
	if (!EFI_ERROR(ret)) {
		if (nb != plan->disk.nb_entries ||
		    CompareMem(&hdr, &plan->disk.hdr, sizeof(hdr)) ||
		    CompareMem(entries, plan->disk.entries,
			       nb * sizeof(struct gpt_partition)))
			ret = EFI_COMPROMISED_DATA;
	}

	FreePool(entries);

	return ret;
}

static EFI_STATUS image_expanded_size(EFI_FILE_IO_INTERFACE *io, CHAR8 *name,
				      UINT64 *size)
{
	EFI_STATUS ret;
	CHAR16 *name16;
	EFI_FILE *file = NULL;
	struct sparse_header sph;
	UINTN nsize, file_size = 0;

	name16 = stra_to_str(name);
	if (!name16)
		return EFI_OUT_OF_RESOURCES;

	ret = uefi_get_file_size(io, name16, &file_size);
	if (EFI_ERROR(ret)) {
		FreePool(name16);
		return ret;
	}

	ret = uefi_open_file(io, name16, &file);
	FreePool(name16);
	if (EFI_ERROR(ret))
		return ret;

	nsize = sizeof(sph);
	ret = uefi_call_wrapper(file->Read, 3, file, &nsize, &sph);
	uefi_call_wrapper(file->Close, 1, file);
	if (EFI_ERROR(ret))
		return ret;

	if (nsize == sizeof(sph) && sph.magic == SPARSE_HEADER_MAGIC &&
	    sph.blk_sz)
		*size = (UINT64)sph.blk_sz * sph.total_blks;
	else
		*size = file_size;

	return EFI_SUCCESS;
}

static void set_error(struct installer_plan *plan, const CHAR8 *fmt, ...)
{
	va_list args;

	if (!plan)
		return;

	va_start(args, fmt);
	efi_vsnprintf(plan->last_error, sizeof(plan->last_error), fmt, args);
	va_end(args);
}

enum installer_cmd_verdict installer_plan_check_command(struct installer_plan *plan,
							INTN argc, CHAR8 **argv,
							EFI_FILE_IO_INTERFACE *io,
							CHAR8 *err, UINTN err_size)
{
	EFI_STATUS ret;
	CHAR16 *label16;
	struct installer_new_part *part;
	UINT64 total = 0, size = 0;
	INTN i;
	enum installer_cmd_verdict verdict = INSTALLER_CMD_REJECT;

	if (!plan || argc < 1 || !argv || !argv[0]) {
		if (err && err_size)
			efi_snprintf(err, err_size, (CHAR8 *)"Empty command");
		return INSTALLER_CMD_REJECT;
	}

	if (!strcmp((CHAR8 *)argv[0], (CHAR8 *)"flashing")) {
		if (argc != 2) {
			if (err && err_size)
				efi_snprintf(err, err_size,
					     (CHAR8 *)"Malformed flashing command");
			return INSTALLER_CMD_REJECT;
		}

		if (!strcmp((CHAR8 *)argv[1], (CHAR8 *)"unlock") ||
		    !strcmp((CHAR8 *)argv[1], (CHAR8 *)"lock")) {
			/* A coexistence install deliberately leaves the
			   device state alone: unlocking would wipe the data
			   partitions of the selected disk. */
			if (plan->mode == INSTALLER_MODE_REGION)
				return INSTALLER_CMD_SKIP;

			return INSTALLER_CMD_OK;
		}

		if (err && err_size)
			efi_snprintf(err, err_size,
				     (CHAR8 *)"Unsupported flashing sub-command: %a",
				     argv[1]);
		return INSTALLER_CMD_REJECT;
	}

	if (!strcmp((CHAR8 *)argv[0], (CHAR8 *)"continue"))
		return argc == 1 ? INSTALLER_CMD_OK : INSTALLER_CMD_REJECT;

	if (!strcmp((CHAR8 *)argv[0], (CHAR8 *)"flash")) {
		if (argc < 3) {
			if (err && err_size)
				efi_snprintf(err, err_size,
					     (CHAR8 *)"Malformed flash command");
			return INSTALLER_CMD_REJECT;
		}

		if (!strcmp((CHAR8 *)argv[1], (CHAR8 *)"gpt")) {
			if (argc != 3) {
				if (err && err_size)
					efi_snprintf(err, err_size,
						     (CHAR8 *)"Malformed flash gpt command");
				return INSTALLER_CMD_REJECT;
			}

			ret = image_expanded_size(io, argv[2], &size);
			if (EFI_ERROR(ret)) {
				if (err && err_size)
					efi_snprintf(err, err_size,
						     (CHAR8 *)"Cannot read %a", argv[2]);
				return INSTALLER_CMD_REJECT;
			}

			return INSTALLER_CMD_OK;
		}

		label16 = stra_to_str(argv[1]);
		if (!label16)
			return INSTALLER_CMD_REJECT;

		part = find_new_part(plan, label16);
		FreePool(label16);

		if (!part) {
			if (err && err_size)
				efi_snprintf(err, err_size,
					     (CHAR8 *)"Partition '%a' is not part of the plan",
					     argv[1]);
			return INSTALLER_CMD_REJECT;
		}

		for (i = 2; i < argc; i++) {
			ret = image_expanded_size(io, argv[i], &size);
			if (EFI_ERROR(ret)) {
				if (err && err_size)
					efi_snprintf(err, err_size,
						     (CHAR8 *)"Cannot read %a", argv[i]);
				return INSTALLER_CMD_REJECT;
			}

			if (size > part->bytes || total > part->bytes - size) {
				if (err && err_size)
					efi_snprintf(err, err_size,
						     (CHAR8 *)"%a does not fit in %a",
						     argv[i], argv[1]);
				return INSTALLER_CMD_REJECT;
			}

			total += size;
		}

		return INSTALLER_CMD_OK;
	}

	if (!strcmp((CHAR8 *)argv[0], (CHAR8 *)"erase") ||
	    !strcmp((CHAR8 *)argv[0], (CHAR8 *)"format")) {
		if (argc != 2) {
			if (err && err_size)
				efi_snprintf(err, err_size,
					     (CHAR8 *)"Malformed %a command", argv[0]);
			return INSTALLER_CMD_REJECT;
		}

		label16 = stra_to_str(argv[1]);
		if (!label16)
			return INSTALLER_CMD_REJECT;

		part = find_new_part(plan, label16);
		FreePool(label16);

		if (!part) {
			if (err && err_size)
				efi_snprintf(err, err_size,
					     (CHAR8 *)"Partition '%a' is not part of the plan",
					     argv[1]);
			return INSTALLER_CMD_REJECT;
		}

		return INSTALLER_CMD_OK;
	}

	if (err && err_size)
		efi_snprintf(err, err_size, (CHAR8 *)"Unsupported command: %a",
			     argv[0]);

	return verdict;
}

struct precheck_ctx {
	struct installer_plan *plan;
	EFI_FILE_IO_INTERFACE *io;
	CHAR8 err[160];
};

static EFI_STATUS precheck_line(char *line, VOID *context)
{
	struct precheck_ctx *ctx = context;
	CHAR8 *argv[16];
	INTN argc = 0;
	EFI_STATUS ret;

	ret = string_to_argv(line, &argc, argv, ARRAY_SIZE(argv), " \t", " \t");
	if (EFI_ERROR(ret))
		return EFI_INVALID_PARAMETER;

	switch (installer_plan_check_command(ctx->plan, argc, argv, ctx->io,
					     ctx->err, sizeof(ctx->err))) {
	case INSTALLER_CMD_OK:
	case INSTALLER_CMD_SKIP:
		return EFI_SUCCESS;
	default:
		set_error(ctx->plan, (CHAR8 *)"%a", ctx->err);
		return EFI_ACCESS_DENIED;
	}
}

EFI_STATUS installer_plan_precheck(struct installer_plan *plan,
				   EFI_FILE_IO_INTERFACE *io)
{
	EFI_STATUS ret;
	VOID *data = NULL;
	UINTN size = 0, i;
	struct precheck_ctx ctx;

	if (!plan || !io)
		return EFI_INVALID_PARAMETER;

	if (plan->mode == INSTALLER_MODE_NONE)
		return EFI_INVALID_PARAMETER;

	plan->last_error[0] = '\0';

	ret = verify_disk_identity(plan);
	if (EFI_ERROR(ret)) {
		set_error(plan, (CHAR8 *)"The selected disk changed (status %r)",
			  ret);
		return ret;
	}

	if (plan->disk.gpt_loaded) {
		ret = verify_gpt_unchanged(plan);
		if (EFI_ERROR(ret)) {
			set_error(plan, (CHAR8 *)"The partition table changed (status %r)",
				  ret);
			return ret;
		}

		if (plan->mode == INSTALLER_MODE_REGION) {
			for (i = 0; i < plan->template_nb; i++) {
				if (!label_conflict(plan, plan->template_parts[i].label))
					continue;

				set_error(plan, (CHAR8 *)"Partition name conflict: %s",
					  plan->template_parts[i].label);
				return EFI_INVALID_PARAMETER;
			}
		}
	}

	if (plan->mode == INSTALLER_MODE_REGION &&
	    installer_plan_free_entries(plan) < plan->template_nb) {
		set_error(plan, (CHAR8 *)"NOT ENOUGH FREE GPT ENTRIES");
		return EFI_OUT_OF_RESOURCES;
	}

	ret = uefi_read_file(io, INSTALLER_BATCH_FILE, &data, &size);
	if (EFI_ERROR(ret)) {
		set_error(plan, (CHAR8 *)"Cannot read installer.cmd (status %r)",
			  ret);
		return ret;
	}

	memset_s(&ctx, sizeof(ctx), 0, sizeof(ctx));
	ctx.plan = plan;
	ctx.io = io;

	ret = parse_text_buffer(data, size, precheck_line, &ctx);
	FreePool(data);

	if (EFI_ERROR(ret) && !plan->last_error[0])
		set_error(plan, (CHAR8 *)"Invalid installer.cmd (status %r)", ret);

	return ret;
}

/*
 * ---------------------------------------------------------------------------
 * Session write guard
 * ---------------------------------------------------------------------------
 */

EFI_STATUS installer_plan_guard_begin(struct installer_plan *plan)
{
	EFI_STATUS ret;
	EFI_BLOCK_IO *bio = NULL;

	if (!plan || !plan->disk.handle)
		return EFI_INVALID_PARAMETER;

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, plan->disk.handle,
				&BlockIoProtocol, (VOID **)&bio);
	if (EFI_ERROR(ret) || !bio)
		return EFI_DEVICE_ERROR;

	installer_guard_reset();

	ret = installer_guard_bind(plan->disk.handle, bio);
	if (EFI_ERROR(ret))
		return ret;

	installer_guard_set_phase(INSTALLER_GUARD_DENY_ALL);

	return EFI_SUCCESS;
}

EFI_STATUS installer_plan_guard_allow_gpt_meta(struct installer_plan *plan)
{
	EFI_STATUS ret;
	struct gpt_header backup;
	UINT64 bs, entries_size, entries_blocks;

	if (!plan)
		return EFI_INVALID_PARAMETER;

	if (plan->mode == INSTALLER_MODE_WHOLE_DISK) {
		/* The user explicitly asked for the whole disk to be erased:
		   everything on the bound disk may be written, and the table
		   may be recreated.  No other disk is ever reachable. */
		installer_guard_clear_ranges();
		installer_guard_set_phase(INSTALLER_GUARD_GPT_RECREATE);

		return installer_guard_allow_range(0, plan->disk.capacity_bytes);
	}

	bs = plan->disk.block_size;
	entries_size = (UINT64)plan->disk.hdr.number_of_entries *
		plan->disk.hdr.size_of_entry;
	entries_blocks = DIV_ROUND_UP(entries_size, bs);

	ret = gpt_installer_backup_header(&backup);
	if (EFI_ERROR(ret))
		return ret;

	installer_guard_clear_ranges();
	installer_guard_set_phase(INSTALLER_GUARD_GPT_META);

	ret = installer_guard_allow_range(plan->disk.hdr.my_lba * bs,
					  (plan->disk.hdr.my_lba + 1) * bs);
	if (EFI_ERROR(ret))
		return ret;

	ret = installer_guard_allow_range(plan->disk.hdr.entries_lba * bs,
					  (plan->disk.hdr.entries_lba +
					   entries_blocks) * bs);
	if (EFI_ERROR(ret))
		return ret;

	ret = installer_guard_allow_range(backup.my_lba * bs,
					  (backup.my_lba + 1) * bs);
	if (EFI_ERROR(ret))
		return ret;

	return installer_guard_allow_range(backup.entries_lba * bs,
					   (backup.entries_lba + entries_blocks) * bs);
}

EFI_STATUS installer_plan_guard_allow_partitions(struct installer_plan *plan)
{
	EFI_STATUS ret;
	UINT64 bs;
	UINTN i;

	if (!plan)
		return EFI_INVALID_PARAMETER;

	bs = plan->disk.block_size;

	installer_guard_clear_ranges();
	installer_guard_set_phase(INSTALLER_GUARD_PARTITIONS);

	for (i = 0; i < plan->new_part_nb; i++) {
		ret = installer_guard_allow_range(plan->new_parts[i].start_lba * bs,
						  plan->new_parts[i].end_lba * bs);
		if (EFI_ERROR(ret))
			return ret;

		ret = installer_guard_allow_label(plan->new_parts[i].label);
		if (EFI_ERROR(ret))
			return ret;

		/* userdata and data are aliases of each other. */
		if (!StrCmp(plan->new_parts[i].label, L"userdata")) {
			ret = installer_guard_allow_label(L"data");
			if (EFI_ERROR(ret))
				return ret;
		} else if (!StrCmp(plan->new_parts[i].label, L"data")) {
			ret = installer_guard_allow_label(L"userdata");
			if (EFI_ERROR(ret))
				return ret;
		}
	}

	return EFI_SUCCESS;
}

void installer_plan_guard_revoke(struct installer_plan *plan)
{
	installer_guard_reset();

	if (!plan)
		return;

	plan->erase_confirm_1 = FALSE;
	plan->erase_confirm_2 = FALSE;
	plan->region_confirmed = FALSE;
}

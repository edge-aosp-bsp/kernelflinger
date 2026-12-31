/*
 * Copyright (c) 2014, Intel Corporation
 * All rights reserved.
 *
 * Authors: Sylvain Chouleur <sylvain.chouleur@intel.com>
 *          Jeremy Compostella <jeremy.compostella@intel.com>
 *          Jocelyn Falempe <jocelyn.falempe@intel.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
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
#include "uefi_utils.h"
#include "gpt.h"
#include "gpt_bin.h"
#include "storage.h"
#include "pci.h"

#define PROTECTIVE_MBR 0xEE

struct legacy_partition {
	UINT8	status;
	UINT8	f_head;
	UINT8	f_sect;
	UINT8	f_cyl;
	UINT8	type;
	UINT8	l_head;
	UINT8	l_sect;
	UINT8	l_cyl;
	UINT32	f_lba;
	UINT32	num_sect;
} __attribute__((packed));

struct mbr_chs {
	uint8_t head;
	uint8_t sector; /* sector in bits 5-0, 7-6 hi bits of cyl */
	uint8_t cylinder;
} __attribute__((__packed__));

struct mbr_entry {
	uint8_t status;
	struct mbr_chs first_chs;
	uint8_t type;
	struct mbr_chs last_chs;
	uint32_t first_lba;
	uint32_t lba_count;
} __attribute__((__packed__));

struct mbr {
	uint32_t disk_sig;
	uint16_t reserved;
	struct mbr_entry entries[4];
	uint16_t sig;
} __attribute__((__packed__));

#define GPT_REVISION 0x00010000
struct gpt_disk {
	EFI_BLOCK_IO *bio;
	EFI_DISK_IO *dio;
	uint64_t dio_offset;
	uint64_t bio_offset;
	EFI_HANDLE handle;
	BOOLEAN label_prefix_removed;
	logical_unit_t log_unit;
	struct gpt_header gpt_hd;
	struct gpt_partition partitions[GPT_ENTRIES];
};

/* Allow to scan and flash only one disk at a time
 * this disk could be emmc user area or emmc gpp */
static struct gpt_disk sdisk;

/* Installer session binding.  Disabled by default. */
static BOOLEAN bound_mode;
static EFI_HANDLE bound_handle;
static EFI_DEVICE_PATH *bound_path;
static struct gpt_header bound_backup_hdr;
struct gpt_disk *pdisk = &sdisk;
static struct gpt_disk vm_disk;
uint64_t vm_offset = 0;

static EFI_STATUS calculate_crc32(void *data, UINTN size, UINT32 *crc)
{
	EFI_STATUS ret;

	ret = uefi_call_wrapper(BS->CalculateCrc32, 3, data, size, crc);
	if (EFI_ERROR(ret))
		efi_perror(ret, L"CalculateCrc32 failed");
	return ret;
}

static EFI_STATUS set_header_crc32(struct gpt_header *gh)
{
	UINT32 crc;
	EFI_STATUS ret;

	gh->header_crc32 = 0;
	ret = calculate_crc32(gh, sizeof(struct gpt_header), &crc);
	gh->header_crc32 = crc;
	return ret;
}

static EFI_STATUS read_gpt_header(struct gpt_disk *disk, UINT64 offset)
{
	EFI_STATUS ret;
	UINT32 saved_crc, crc;

	ret = uefi_call_wrapper(disk->dio->ReadDisk, 5, disk->dio,
				disk->bio->Media->MediaId,
				disk->dio_offset + offset, sizeof(disk->gpt_hd), (VOID *)&disk->gpt_hd);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to read disk for GPT header at %lld",
			   offset);
		return ret;
	}

	saved_crc = disk->gpt_hd.header_crc32;
	disk->gpt_hd.header_crc32 = 0;
	ret = calculate_crc32((void *)&disk->gpt_hd, sizeof(disk->gpt_hd), &crc);
	disk->gpt_hd.header_crc32 = saved_crc;
	if (EFI_ERROR(ret))
		return ret;

	if (crc != disk->gpt_hd.header_crc32)
		return EFI_COMPROMISED_DATA;

	return EFI_SUCCESS;
}

static EFI_STATUS read_master_gpt_header(struct gpt_disk *disk)
{
	return read_gpt_header(disk, disk->bio->Media->BlockSize);
}

static EFI_STATUS read_backup_gpt_header(struct gpt_disk *disk)
{
	return read_gpt_header(disk, pdisk->bio->Media->LastBlock *
			       disk->bio->Media->BlockSize);
}

static BOOLEAN is_gpt_device(struct gpt_header *gpt)
{
	return CompareMem(gpt->signature, EFI_PTAB_HEADER_ID, sizeof(gpt->signature)) == 0;
}

static EFI_STATUS read_gpt_partitions(struct gpt_disk *disk)
{
	EFI_STATUS ret;
	UINTN offset;
	UINTN size;
	UINT32 crc;

	if (disk->gpt_hd.number_of_entries > GPT_ENTRIES) {
		error(L"Maximum number of partition supported is %d", GPT_ENTRIES);
		return EFI_UNSUPPORTED;
	}

	if (disk->gpt_hd.size_of_entry != GPT_ENTRY_SIZE) {
		error(L"Invalid GPT entry size %d, expected %d", disk->gpt_hd.size_of_entry, GPT_ENTRY_SIZE);
		return EFI_UNSUPPORTED;
	}

	offset = disk->bio->Media->BlockSize * disk->gpt_hd.entries_lba;
	size = ((UINTN)disk->gpt_hd.number_of_entries) * disk->gpt_hd.size_of_entry;

	if (size > sizeof(disk->partitions)) {
		error(L"GPT partition table size %d exceeds buffer size %d", size, sizeof(disk->partitions));
		return EFI_UNSUPPORTED;
	}

	ret = uefi_call_wrapper(disk->dio->ReadDisk, 5, disk->dio, disk->bio->Media->MediaId, disk->dio_offset + offset, size, disk->partitions);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to read GPT partitions");
		return ret;
	}

	ret = calculate_crc32(disk->partitions, size, &crc);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to compute partition entries CRC32");
		return ret;
	}

	return disk->gpt_hd.entries_crc32 == crc ? EFI_SUCCESS : EFI_COMPROMISED_DATA;
}

static EFI_STATUS gpt_prepare_disk(EFI_HANDLE handle, struct gpt_disk *disk)
{
	EFI_STATUS ret;

	/* Call to connect to the controller. Don't check for errors
	 * as it will report error if the controller is already
	 * connected (when not booted in 'fast boot' mode) */
	uefi_call_wrapper(BS->ConnectController, 4, handle, NULL, NULL, TRUE);

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, handle, &BlockIoProtocol, (VOID *)&disk->bio);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to get block io protocol");
		return ret;
	}

	if (disk->bio->Media->LogicalPartition ||
			disk->bio->Media->ReadOnly)
		return EFI_INVALID_PARAMETER;

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, handle, &DiskIoProtocol, (VOID *)&disk->dio);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to get disk io protocol");
		return ret;
	}

	ret = read_master_gpt_header(disk);
	if (EFI_ERROR(ret)) {
		if (ret != EFI_COMPROMISED_DATA)
			return ret;

		debug(L"Master GPT header is corrupted");
		ret = read_backup_gpt_header(disk);
	}

	return ret;
}

static EFI_STATUS gpt_list_partition_on_disk(struct gpt_disk *disk)
{
	EFI_STATUS ret;

	if (!is_gpt_device(&disk->gpt_hd))
		return EFI_NOT_FOUND;

	ret = read_gpt_partitions(disk);
	if (EFI_ERROR(ret)) {
		if (ret != EFI_COMPROMISED_DATA)
			return ret;

		debug(L"Master GPT entries array is corrupted");
		ret = read_backup_gpt_header(disk);
		if (EFI_ERROR(ret))
			return ret;
	}

	ret = read_gpt_partitions(disk);
	if (EFI_ERROR(ret))
		return ret;

	return EFI_SUCCESS;
}

/* Given the logical unit, find the disk and caches
 * information into the global sdisk variable */
static EFI_STATUS gpt_cache_partition(logical_unit_t log_unit)
{
	EFI_STATUS ret;
	EFI_HANDLE *handles;
	UINTN nb_handle = 0;
	UINTN i;
	BOOLEAN found = FALSE;
	EFI_DEVICE_PATH *device_path;

	/* if  already cached, return */
	if (sdisk.dio && sdisk.log_unit == log_unit)
		return EFI_SUCCESS;

	if (bound_mode) {
		if (log_unit != LOGICAL_UNIT_USER)
			return EFI_UNSUPPORTED;
		if (sdisk.dio && sdisk.handle == bound_handle)
			return EFI_SUCCESS;
		return gpt_installer_bind(bound_handle);
	}

	ret = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &BlockIoProtocol, NULL, &nb_handle, &handles);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to locate Block IO Protocol");
		return ret;
	}
	debug(L"Found %d block io protocols", nb_handle);

	for (i = 0; i < nb_handle && !found; i++) {
		/* Check if the logical unit match the requested one */
		device_path = DevicePathFromHandle(handles[i]);
		ret = storage_check_logical_unit(device_path, log_unit);
		if (EFI_ERROR(ret))
			continue;

		ZeroMem(&sdisk, sizeof(sdisk));
		ret = gpt_prepare_disk(handles[i], &sdisk);
		if (EFI_ERROR(ret) && ret != EFI_COMPROMISED_DATA)
			continue;
		debug(L"Found disk as block io %d for logical unit %d", i, log_unit);

		sdisk.handle = handles[i];
		sdisk.log_unit = log_unit;
		found = TRUE;
	}
	if (!found) {
		error(L"No disk found for logical unit %d", log_unit);
		ret = EFI_NOT_FOUND;
		goto free_handles;
	}

	ret = gpt_list_partition_on_disk(&sdisk);
	/* ignore if there are no gpt partition on the system disk */
	if (EFI_ERROR(ret)) {
		ZeroMem(&sdisk.gpt_hd, sizeof(struct gpt_header));
	}
	ret = EFI_SUCCESS;
free_handles:
	FreePool(handles);
	return ret;
}

void gpt_free_cache(void)
{
	ZeroMem(&sdisk, sizeof(sdisk));
}

EFI_STATUS gpt_sync(void)
{
	EFI_STATUS ret;

	if (!sdisk.bio)
		return EFI_SUCCESS;

	ret = uefi_call_wrapper(sdisk.bio->FlushBlocks, 1, pdisk->bio);
	if (EFI_ERROR(ret))
		efi_perror(ret, L"Failed to flush block io interface");

	return ret;
}

EFI_STATUS gpt_refresh(void)
{
	EFI_STATUS ret;

	ret = gpt_sync();
	if (EFI_ERROR(ret))
		return ret;

	/* Nothing cached, just return */
	if (!pdisk->bio)
		return EFI_SUCCESS;

	ret = uefi_call_wrapper(BS->ReinstallProtocolInterface, 4, pdisk->handle, &BlockIoProtocol, pdisk->bio, pdisk->bio);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to Reinstall block io interface on System disk");
		return ret;
	}
	/* invalid gpt cache to force to get new handle next time */
	gpt_free_cache();

	return EFI_SUCCESS;
}


EFI_STATUS gpt_get_root_disk(struct gpt_partition_interface *gpart, logical_unit_t log_unit)
{
	EFI_STATUS ret;

	if (!gpart)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	gpart->part.starting_lba = 0;
	gpart->part.ending_lba = pdisk->bio->Media->LastBlock;
	gpart->bio = pdisk->bio;
	gpart->dio = pdisk->dio;

	return EFI_SUCCESS;
}

/* OneAndroid adds the "android_" prefix to the Android partition
   labels for the android partitions. However, we also have to support
   non-android partitions which are not prefixed with the "android_"
   string.  To support both case at the same time,
   gpt_find_partition(LABEL) looks for both the requested LABEL and
   L"android_" LABEL strings. */

static const CHAR16 ANDROID_PREFIX[] = L"android_";

static CHAR16 *make_android_label(const CHAR16 *label)
{
	EFI_STATUS ret;
	static CHAR16 android_label[GPT_NAME_LEN];
	static CHAR16 *suffix = &android_label[ARRAY_SIZE(ANDROID_PREFIX) - 1];
	UINTN label_size = StrLen(label) * sizeof(CHAR16);

	if (!*android_label) {
		ret = memcpy_s(android_label, sizeof(android_label), ANDROID_PREFIX, sizeof(ANDROID_PREFIX));
		if (EFI_ERROR(ret))
			return NULL;
	}

	if (label_size + sizeof(ANDROID_PREFIX) > sizeof(android_label))
		return NULL;

	ret = memcpy_s(suffix, label_size + sizeof(CHAR16), label, label_size + sizeof(CHAR16));
	return (ret == EFI_SUCCESS) ? (android_label) : (NULL);
}

static struct gpt_partition *gpt_find_partition(const CHAR16 *label)
{
	UINTN p;
	CHAR16 *android_label;

	android_label = make_android_label(label);

	for (p = 0; p < pdisk->gpt_hd.number_of_entries; p++) {
		struct gpt_partition *part;

		part = &pdisk->partitions[p];
		if (!CompareGuid(&part->type, &NullGuid))
			continue;

		if (StrCmp(part->name, label) &&
		    (!android_label || StrCmp(part->name, android_label))) {
			continue;
		}

		debug(L"Found label %s in partition %d", label, p);
		return part;
	}

	return NULL;
}

static struct gpt_partition *gpt_find_partition_by_uuid(EFI_GUID * uuid)
{
	UINTN p;

	for (p = 0; p < sdisk.gpt_hd.number_of_entries; p++) {
		struct gpt_partition *part;

		part = &sdisk.partitions[p];
		if (CompareGuid(&part->unique, uuid))
			continue;


		debug(L"Found partition %d", p);
		return part;
	}

	return NULL;
}


/* OneAndroid adds the "android_" prefix to the Android partition
   labels for the android partitions.  When exposing the partition
   information outside of this module we have to make sure that this
   prefix has been removed.  */

static void copy_part(struct gpt_partition *in, struct gpt_partition *out)
{
	static const UINTN PREFIX_LEN = ARRAY_SIZE(ANDROID_PREFIX) - 1;

	CopyMem(out, in, sizeof(*in));
	if (!memcmp(in->name, ANDROID_PREFIX, PREFIX_LEN * sizeof(CHAR16)))
		CopyMem(out->name,
			&in->name[PREFIX_LEN],
			sizeof(out->name) - PREFIX_LEN * sizeof(CHAR16));
}

#ifdef MULTI_USER
EFI_STATUS get_dedicated_disk(struct gpt_partition_interface *gpart)
{
	EFI_STATUS ret;
	EFI_HANDLE *handles;
	UINTN nb_handle = 0;
	PCI_DEVICE_PATH *boot_device;
	PCI_DEVICE_PATH *exclude_device;
	EFI_DEVICE_PATH *device;
	PCI_DEVICE_PATH *pci;
	EFI_BLOCK_IO *bio;
	UINTN i;
	EFI_HANDLE boot_handle = get_boot_device_handle();
	EFI_DEVICE_PATH *exclude_device_path = get_exclude_device();

	device = DevicePathFromHandle(boot_handle);
	if (!device)
		return EFI_NOT_FOUND;

	boot_device = get_pci_device_path(device);
	if (boot_device == NULL)
		return EFI_NOT_FOUND;

	if(exclude_device_path != NULL) {
		exclude_device = get_pci_device_path(exclude_device_path);
		if (exclude_device == NULL)
			return EFI_NOT_FOUND;
	}
	else
		exclude_device = NULL;

	ret = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol,
				&BlockIoProtocol, NULL, &nb_handle, &handles);
	if (EFI_ERROR(ret))
		return EFI_NOT_FOUND;

	gpart->bio = NULL;
	gpart->handle = 0;
	memset_s(&gpart->part, sizeof(gpart->part), 0, sizeof(gpart->part));
	for (i = 0; i < nb_handle; i++) {
		device = DevicePathFromHandle(handles[i]);
		if (device == NULL)
			continue;

		pci = get_pci_device_path(device);
		if (pci == NULL)
			continue;

		if (boot_device->Function == pci->Function &&
				boot_device->Device == pci->Device)
			continue;

		if (exclude_device != NULL && exclude_device->Function == pci->Function &&
				exclude_device->Device == pci->Device)
			continue;

		ret = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i], &BlockIoProtocol, (VOID *)&bio);
		if (EFI_ERROR(ret))
			continue;

		ret = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i], &DiskIoProtocol, (VOID *)&gpart->dio);
		if (EFI_ERROR(ret))
			continue;

		gpart->handle = handles[i];
		gpart->bio = bio;
		gpart->part.starting_lba = 0;
		gpart->part.ending_lba = bio->Media->LastBlock;
		break;
	}
	FreePool(handles);

	if (gpart->handle == 0)
		return EFI_NOT_FOUND;

	debug(L"dedicated data parition blocks: 0x%X", gpart->part.ending_lba + 1);
	return EFI_SUCCESS;
}
#endif /* MULTI_USER  */

EFI_STATUS gpt_get_efi_partition( struct gpt_partition_interface *gpart)
{
	struct gpt_partition *part;
    UINTN p;
	if (!gpart)
		return EFI_INVALID_PARAMETER;
	for (p = 0; p < sdisk.gpt_hd.number_of_entries; p++) {
		part = &sdisk.partitions[p];
		if (!CompareGuid(&part->type, &NullGuid))
			continue;
		if (0 == CompareGuid(&part->type, &EfiPartTypeSystemPartitionGuid)) {
			debug(L"find EFI System guid is matched");
			copy_part(part, &gpart->part);
			gpart->bio = sdisk.bio;
			gpart->dio = sdisk.dio;
			gpart->handle = sdisk.handle;
		    return EFI_SUCCESS;
		}else {
			continue;
		}
	}
	return EFI_NOT_FOUND;
}
EFI_STATUS gpt_get_partition_by_label(const CHAR16 *label,
				      struct gpt_partition_interface *gpart,
				      logical_unit_t log_unit)
{
	struct gpt_partition *part;
	EFI_STATUS ret;

	if (!label || !gpart)
		return EFI_INVALID_PARAMETER;

	#ifdef MULTI_USER
	/* if dynamic partition enabled, data partition's name is "userdata";
	 * if dynamic partition disabled, data partition's name is "data"
	 */
	if (!StrCmp(label, L"userdata") || !StrCmp(label, L"data")) {
		ret = get_dedicated_disk(gpart);
		if (ret == EFI_SUCCESS) {
			CopyMem(gpart->part.name, label, sizeof(gpart->part.name));
			return EFI_SUCCESS;
		}
	}
	#endif /* MULTI_USER  */

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	part = gpt_find_partition(label);
	if (part) {
		copy_part(part, &gpart->part);
		gpart->bio = pdisk->bio;
		gpart->dio = pdisk->dio;
		gpart->handle = pdisk->handle;
		gpart->dio_offset = pdisk->dio_offset;
		return EFI_SUCCESS;
	}

	if (!StrCmp(label, L"userdata"))
		return gpt_get_partition_by_label(L"data", gpart, log_unit);

	return EFI_NOT_FOUND;
}

EFI_STATUS gpt_list_partition(struct gpt_partition_interface **gpartlist, UINTN *part_count, logical_unit_t log_unit)
{
	EFI_STATUS ret;
	UINTN p;

	if (!gpartlist || !part_count)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	*part_count = 0;
	if (!pdisk->gpt_hd.number_of_entries)
		return EFI_SUCCESS;

	*gpartlist = AllocatePool(pdisk->gpt_hd.number_of_entries * sizeof(struct gpt_partition_interface));
	if (!*gpartlist)
		return EFI_OUT_OF_RESOURCES;

	for (p = 0; p < pdisk->gpt_hd.number_of_entries; p++) {
		struct gpt_partition *part;
		struct gpt_partition_interface *parti;

		part = &pdisk->partitions[p];
		if (!CompareGuid(&part->type, &NullGuid) || !part->name[0])
			continue;

		parti = &(*gpartlist)[(*part_count)];
		parti->bio = pdisk->bio;
		parti->dio = pdisk->dio;
		copy_part(part, &parti->part);
		(*part_count)++;
	}

	if (!*part_count)
		FreePool(*gpartlist);

	return EFI_SUCCESS;
}

static void gpt_new(struct gpt_header *gh, UINTN start_lba, UINTN blocksize, UINTN lastblock)
{
	UINTN gpt_size;

	ZeroMem(gh, sizeof(struct gpt_header));
	CopyMem(gh->signature, "EFI PART", 8);

	gh->revision = GPT_REVISION;
	gh->size = sizeof(*gh);

	/* All the math assumes that total size of pentries is
	 * some multiple of sector size */
	gh->number_of_entries = GPT_ENTRIES;
	gh->size_of_entry = GPT_ENTRY_SIZE;
	gpt_size = 1 + (gh->number_of_entries * gh->size_of_entry / blocksize);
	/* if start_lba is forced, use it, otherwise start at 1 MiB */
	if (start_lba && start_lba > 2 + gpt_size)
		gh->first_usable_lba = start_lba;
	else
		gh->first_usable_lba = MiB / blocksize;
	gh->last_usable_lba = ALIGN_DOWN(lastblock - (gpt_size), (MiB / blocksize)) - 1;

	debug(L"first usable lba %lld, last usable lba %lld",
	      gh->first_usable_lba, gh->last_usable_lba);
	/* TODO generate unique UUID for disk */
}

/*
 * check that the list of partitions to write to the gpt table
 * is well formated, fit inside the disk, and calculate the size
 * of the partition with "-1" length if any
 */
static EFI_STATUS gpt_check_partition_list(UINTN part_count, struct gpt_bin_part *gbp)
{
	UINTN i;
	UINT64 totsize = 0;
	UINT64 disksize;
	INTN part_data = -1;

	for (i = 0; i < part_count; i++) {
		if (gbp[i].length == 0 || gbp[i].length < -1) {
			error(L"Wrong length for partition %d", i);
			return EFI_INVALID_PARAMETER;
		}
		if (gbp[i].length == -1) {
			if (part_data >= 0) {
				error(L"More than 1 partition has -1 length %d", i);
				return EFI_INVALID_PARAMETER;
			}
			part_data = i;
			continue;
		}
		totsize += gbp[i].length;
	}
	disksize = ((pdisk->gpt_hd.last_usable_lba + 1 - pdisk->gpt_hd.first_usable_lba) * pdisk->bio->Media->BlockSize) / MiB;

	if (totsize > disksize) {
		error(L"partitions are bigger than the disk, partitions %lld MiB disk %lld MiB", totsize, disksize);
		return EFI_INVALID_PARAMETER;
	}
	gbp[part_data].length = disksize - totsize;
	return EFI_SUCCESS;
}

static VOID gpt_fill_entries(UINTN part_count, struct gpt_bin_part *gbp, struct gpt_partition *gp)
{
	UINT64 start_lba;
	UINTN i;

	/* align on MiB boundaries ??? */
	start_lba = pdisk->gpt_hd.first_usable_lba;

	for (i = 0; i < part_count; i++) {
		CopyMem(&gp[i].name, &gbp[i].label, sizeof(gp[i].name));
		CopyMem(&gp[i].type, &gbp[i].type, sizeof(EFI_GUID));
		CopyMem(&gp[i].unique, &gbp[i].uuid, sizeof(EFI_GUID));
		gp[i].starting_lba = start_lba;
		gp[i].ending_lba = start_lba - 1 + gbp[i].length * (MiB / pdisk->bio->Media->BlockSize);
		start_lba = gp[i].ending_lba + 1;
		debug(L"partition %s, start %lld, end %lld", gp[i].name, gp[i].starting_lba, gp[i].ending_lba);
	}
}

static EFI_STATUS gpt_write_mbr(void)
{
	struct mbr mbr;
	EFI_STATUS ret;

	/* Write protective MBR */
	ZeroMem(&mbr, sizeof(mbr));
	mbr.sig = 0xAA55;
	mbr.entries[0].type = PROTECTIVE_MBR;
	mbr.entries[0].first_lba = 1;
	if (pdisk->bio->Media->LastBlock > 0xFFFFFFFFULL)
		mbr.entries[0].lba_count = 0xFFFFFFFFULL;
	else
		mbr.entries[0].lba_count = pdisk->bio->Media->LastBlock;

	ret = installer_guard_check_io(pdisk->handle, pdisk->bio,
				       pdisk->dio_offset + 440, sizeof(struct mbr));
	if (EFI_ERROR(ret))
		return ret;

	ret = uefi_call_wrapper(pdisk->dio->WriteDisk, 5, pdisk->dio, pdisk->bio->Media->MediaId,
				pdisk->dio_offset + 440, sizeof(struct mbr), &mbr);
	if (EFI_ERROR(ret))
		error(L"Couldn't write MBR");

	return ret;
}

static EFI_STATUS gpt_write_table_to_disk(struct gpt_header *gh)
{
	UINT64 entries_offset, header_offset, entries_size;
	EFI_STATUS ret;

	entries_size = ((UINT64)gh->number_of_entries) * gh->size_of_entry;
	header_offset = gh->my_lba * pdisk->bio->Media->BlockSize;
	entries_offset = gh->entries_lba * pdisk->bio->Media->BlockSize;

	ret = installer_guard_check_io(pdisk->handle, pdisk->bio,
				       pdisk->dio_offset + header_offset,
				       sizeof(struct gpt_header));
	if (EFI_ERROR(ret))
		return ret;

	ret = uefi_call_wrapper(pdisk->dio->WriteDisk, 5, pdisk->dio, pdisk->bio->Media->MediaId,
				pdisk->dio_offset + header_offset, sizeof(struct gpt_header), gh);
	if (EFI_ERROR(ret)) {
		error(L"Couldn't write GPT header");
		return ret;
	}

	ret = installer_guard_check_io(pdisk->handle, pdisk->bio,
				       pdisk->dio_offset + entries_offset,
				       entries_size);
	if (EFI_ERROR(ret))
		return ret;

	ret = uefi_call_wrapper(pdisk->dio->WriteDisk, 5, pdisk->dio, pdisk->bio->Media->MediaId,
				pdisk->dio_offset + entries_offset, entries_size,
				pdisk->partitions);
	if (EFI_ERROR(ret))
		error(L"Couldn't write GPT entries array");

	return ret;
}

static EFI_STATUS gpt_write_partition_tables(void)
{
	EFI_STATUS ret;
	UINT64 entries_size;
	struct gpt_header *gh;
	struct gpt_header *gh_backup;
	UINT32 crc;

	gh = &pdisk->gpt_hd;

	entries_size = (UINT64)gh->number_of_entries * gh->size_of_entry;
	gh->my_lba = 1;
	gh->alternate_lba = pdisk->bio->Media->LastBlock;
	gh->entries_lba = 2;

	ret = calculate_crc32(pdisk->partitions, entries_size, &crc);
	if (EFI_ERROR(ret))
		return ret;

	gh->entries_crc32 = crc;

	ret = set_header_crc32(gh);
	if (EFI_ERROR(ret))
		return ret;

	debug(L"Write first GPT Header at %d", gh->my_lba);
	ret = gpt_write_table_to_disk(gh);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to write primary GPT header");
		return ret;
	}

	gh_backup = AllocatePool(sizeof(struct gpt_header));
	if (!gh_backup) {
		error(L"Cannot allocate alternate GPT header");
		return EFI_OUT_OF_RESOURCES;
	}

	CopyMem(gh_backup, gh, sizeof(struct gpt_header));

	gh_backup->my_lba = gh->alternate_lba;//no mbr here
	gh_backup->alternate_lba = gh->my_lba;
	gh_backup->entries_lba = gh_backup->my_lba - entries_size / pdisk->bio->Media->BlockSize;

	ret = set_header_crc32(gh_backup);
	if (EFI_ERROR(ret))
		return ret;

	debug(L"Write alternate GPT Header at %d", gh_backup->my_lba);
	ret = gpt_write_table_to_disk(gh_backup);
	FreePool(gh_backup);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to write alternate GPT header");
		return ret;
	}
	debug(L"Write protective MBR");
	ret = gpt_write_mbr();
	if (EFI_ERROR(ret))
		return ret;

	if(pdisk == &sdisk)
		return gpt_refresh();

	return EFI_SUCCESS;
}

EFI_STATUS gpt_create(struct gpt_header *gh, UINTN gh_size,
		      UINT64 start_lba, UINTN part_count, struct gpt_bin_part *gbp, logical_unit_t log_unit)
{
	EFI_STATUS ret;

	if (gh && gbp)
		return EFI_INVALID_PARAMETER;

	/* An installer session only allows a full table recreation in the
	   explicitly authorized whole-disk phase. */
	if (installer_guard_active() &&
	    installer_guard_get_phase() != INSTALLER_GUARD_GPT_RECREATE) {
		error(L"Installer guard: refusing to recreate the partition table");
		return EFI_ACCESS_DENIED;
	}

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	if (gh) {
		if (CompareMem(gh->signature, EFI_PTAB_HEADER_ID, sizeof(gh->signature)) ||
		    gh_size != GPT_HEADER_SIZE + sizeof(pdisk->partitions))
			return EFI_INVALID_PARAMETER;

		CopyMem(&pdisk->gpt_hd, gh, sizeof(pdisk->gpt_hd));
		CopyMem(pdisk->partitions, (char *)gh + GPT_HEADER_SIZE,
			sizeof(pdisk->partitions));
		goto out;
	}

	if (gbp) {
		gpt_new(&pdisk->gpt_hd, start_lba, pdisk->bio->Media->BlockSize,
			pdisk->bio->Media->LastBlock);

		ret = gpt_check_partition_list(part_count, gbp);
		if (EFI_ERROR(ret))
			return ret;

		if (part_count > GPT_ENTRIES) {
			error(L"Maximum number of partition supported is %d", GPT_ENTRIES);
			return EFI_INVALID_PARAMETER;
		}

		memset_s(pdisk->partitions, sizeof(pdisk->partitions), 0, sizeof(pdisk->partitions));
		gpt_fill_entries(part_count, gbp, pdisk->partitions);
		goto out;
	}

	return EFI_INVALID_PARAMETER;

out:
	pdisk->label_prefix_removed = FALSE;
	return gpt_write_partition_tables();
}

static EFI_STATUS get_partition_guid(const CHAR16 *label, EFI_GUID *guid,
				     logical_unit_t log_unit, BOOLEAN uuid)
{
	EFI_STATUS ret;
	struct gpt_partition *part;

	if (!label || !guid)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	part = gpt_find_partition(label);
	if (!part) {
		error(L"Failed to find '%s' partition", label);
		return EFI_NOT_FOUND;
	}

	CopyMem(guid, uuid ? &part->unique : &part->type, sizeof(*guid));

	return EFI_SUCCESS;
}

EFI_STATUS gpt_get_partition_type(const CHAR16 *label, EFI_GUID *type, logical_unit_t log_unit)
{
	return get_partition_guid(label, type, log_unit, FALSE);
}

EFI_STATUS gpt_get_partition_uuid(const CHAR16 *label, EFI_GUID *uuid, logical_unit_t log_unit)
{
	return get_partition_guid(label, uuid, log_unit, TRUE);
}

EFI_STATUS gpt_swap_partition(const CHAR16 *label1, const CHAR16 *label2, logical_unit_t log_unit)
{
	EFI_STATUS ret;
	struct gpt_partition *part1, *part2, save1;

	if (!label1 || !label2)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	part1 = gpt_find_partition(label1);
	if (!part1) {
		error(L"Failed to find '%s' partition", label1);
		return EFI_NOT_FOUND;
	}

	part2 = gpt_find_partition(label2);
	if (!part2) {
		error(L"Failed to find '%s' partition", label2);
		return EFI_NOT_FOUND;
	}

	save1.starting_lba = part1->starting_lba;
	save1.ending_lba = part1->ending_lba;

	part1->starting_lba = part2->starting_lba;
	part1->ending_lba = part2->ending_lba;

	part2->starting_lba = save1.starting_lba;
	part2->ending_lba = save1.ending_lba;

	return gpt_write_partition_tables();
}

static HARDDRIVE_DEVICE_PATH *get_hd_device_path(EFI_DEVICE_PATH *p)
{
	while (!IsDevicePathEndType(p)) {
		if (DevicePathType(p) == MEDIA_DEVICE_PATH
		    && DevicePathSubType(p) == MEDIA_HARDDRIVE_DP)
			return (HARDDRIVE_DEVICE_PATH *)p;
		p = NextDevicePathNode(p);
	}
	return NULL;
}

EFI_STATUS gpt_get_partition_handle(const CHAR16 *label,
				    logical_unit_t log_unit,
				    EFI_HANDLE *handle)
{
	EFI_STATUS ret;
	struct gpt_partition_interface gpart;
	EFI_HANDLE *handles;
	UINTN nb_handle = 0;
	UINTN i;
	EFI_DEVICE_PATH *device_path;
	HARDDRIVE_DEVICE_PATH *hd_path;

	if (!label || !handle)
		return EFI_INVALID_PARAMETER;

	*handle = NULL;

	ret = gpt_get_partition_by_label(label, &gpart, log_unit);
	if (EFI_ERROR(ret)) {
		error(L"Partition '%s' not found", label);
		return ret;
	}

	ret = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &BlockIoProtocol, NULL, &nb_handle, &handles);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Failed to locate Block IO Protocol");
		return ret;
	}

	for (i = 0; i < nb_handle; i++) {
		/* Check if the logical unit match the requested one */
		device_path = DevicePathFromHandle(handles[i]);
		if (bound_mode) {
			if (!bound_path || !is_same_device(device_path, bound_path))
				continue;
		} else {
			ret = storage_check_logical_unit(device_path, log_unit);
			if (EFI_ERROR(ret))
				continue;
		}

		hd_path = get_hd_device_path(device_path);
		if (!hd_path)
			continue;
		if (hd_path->PartitionStart == gpart.part.starting_lba) {
			*handle = handles[i];
			break;
		}
	}

	FreePool(handles);
	return *handle ? EFI_SUCCESS : EFI_NOT_FOUND;
}

EFI_STATUS gpt_get_header(struct gpt_header **header, UINTN *size, logical_unit_t log_unit)
{
	EFI_STATUS ret;

	if (!header || !size)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	*size = sizeof(**header);
	*header = AllocatePool(*size);
	if (!*header)
		return EFI_OUT_OF_RESOURCES;

	return memcpy_s(*header, *size, &pdisk->gpt_hd, *size);
}

EFI_STATUS gpt_get_partitions(struct gpt_partition **partitions, UINTN *size, logical_unit_t log_unit)
{
	EFI_STATUS ret;

	if (!partitions || !size)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	*size = pdisk->gpt_hd.number_of_entries * sizeof(*pdisk->partitions);
	*partitions = AllocatePool(*size);
	if (!*partitions)
		return EFI_OUT_OF_RESOURCES;

	return memcpy_s(*partitions, *size, pdisk->partitions, *size);
}

UINT64 get_partition_start(struct gpt_partition_interface *gparti)
{
	if (gparti == NULL)
		return 0;

	return gparti->part.starting_lba * gparti->bio->Media->BlockSize;
}

UINT64 get_partition_size(struct gpt_partition_interface *gparti)
{
	if (gparti == NULL)
		return 0;

	return (gparti->part.ending_lba + 1 - gparti->part.starting_lba) *
		gparti->bio->Media->BlockSize;
}

UINT64 get_partition_size_by_label(const CHAR16 *label)
{
	EFI_STATUS ret;
	struct gpt_partition_interface gpart;

	ret = gpt_get_partition_by_label(label, &gpart, LOGICAL_UNIT_USER);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Partition %s not found", label);
		return 0;
	}

	return get_partition_size(&gpart);
}

EFI_STATUS read_partition(struct gpt_partition_interface *gparti, INT64 offset, UINT64 len, void *data)
{
	UINT64 partlen;
	UINT64 partoffset;
	EFI_STATUS ret;

	if (gparti == NULL)
		return EFI_INVALID_PARAMETER;

	partlen = get_partition_size(gparti);
	partoffset = gparti->part.starting_lba * gparti->bio->Media->BlockSize;
	if(offset < 0)
		offset += partlen;
	if (offset < 0 || len + offset > partlen) {
		debug(L"attempt to read outside of partition %s, (len %lld offset %lld partition len %lld)",
			gparti->part.name, len, offset, partlen);
		return EFI_END_OF_MEDIA;
	}

	ret = gparti->dio->ReadDisk(gparti->dio, gparti->bio->Media->MediaId,
		partoffset + offset, len, data);
	if (EFI_ERROR(ret))
		efi_perror(ret, L"read partition %s failed", gparti->part.name);

	return ret;
}

EFI_STATUS read_partition_by_label(const CHAR16 *label, INT64 offset, UINT64 len, void *data)
{
	EFI_STATUS ret;
	struct gpt_partition_interface gpart;

	ret = gpt_get_partition_by_label(label, &gpart, LOGICAL_UNIT_USER);
	if (EFI_ERROR(ret)) {
		efi_perror(ret, L"Partition %s not found", label);
		return ret;
	}

	return read_partition(&gpart, offset, len, data);
}

void set_hard_disk()
{
	vm_offset = 0;
	pdisk = &sdisk;
	part_select(0);
}

EFI_STATUS set_vm(const CHAR16 *vm_label)
{
	EFI_STATUS ret;
	struct gpt_partition_interface part1;

	set_hard_disk();
	ret = gpt_get_partition_by_label(vm_label, &part1, LOGICAL_UNIT_USER);
	if (EFI_ERROR(ret)) {
		error(L"Failed to find '%s' partition", vm_label);
		return EFI_NOT_FOUND;
	}

	pdisk = &vm_disk;
	pdisk->bio = sdisk.bio;
	pdisk->dio = sdisk.dio;
	pdisk->handle = sdisk.handle;
	pdisk->dio_offset = sdisk.bio->Media->BlockSize * part1.part.starting_lba;
	pdisk->bio->Media->LastBlock = part1.part.ending_lba - part1.part.starting_lba;
	pdisk->bio->Media->BlockSize = sdisk.bio->Media->BlockSize;
	vm_offset = pdisk->dio_offset;

	ret = gpt_list_partition_on_disk(pdisk);
	if (EFI_ERROR(ret)) {
		ZeroMem(&pdisk->gpt_hd, sizeof(struct gpt_header));
	}

	return EFI_SUCCESS;
}

EFI_STATUS gpt_get_partition_by_uuid( EFI_GUID * uuid,
				      struct gpt_partition_interface *gpart,
				      logical_unit_t log_unit)
{
	struct gpt_partition *part;
	EFI_STATUS ret;

	if (!uuid || !gpart)
		return EFI_INVALID_PARAMETER;

	ret = gpt_cache_partition(log_unit);
	if (EFI_ERROR(ret))
		return ret;

	part = gpt_find_partition_by_uuid(uuid);
	if (part) {
		copy_part(part, &gpart->part);
		gpart->bio = sdisk.bio;
		gpart->dio = sdisk.dio;
		gpart->handle = sdisk.handle;
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}

/*
 * ---------------------------------------------------------------------------
 * Installer bound-disk support.
 *
 * These entry points are only used by an installer session.  They never
 * change the behaviour of the generic GPT code above: as long as no session
 * called gpt_installer_bind(), gpt_cache_partition() keeps enumerating the
 * Block I/O handles exactly as before.
 * ---------------------------------------------------------------------------
 */

static EFI_STATUS inst_prepare_disk(EFI_HANDLE handle, struct gpt_disk *disk)
{
	EFI_STATUS ret;

	uefi_call_wrapper(BS->ConnectController, 4, handle, NULL, NULL, TRUE);

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, handle, &BlockIoProtocol,
				(VOID *)&disk->bio);
	if (EFI_ERROR(ret))
		return ret;

	if (disk->bio->Media->LogicalPartition || disk->bio->Media->ReadOnly)
		return EFI_INVALID_PARAMETER;

	ret = uefi_call_wrapper(BS->HandleProtocol, 3, handle, &DiskIoProtocol,
				(VOID *)&disk->dio);
	if (EFI_ERROR(ret))
		return ret;

	return EFI_SUCCESS;
}

static EFI_STATUS inst_read_header(struct gpt_disk *disk, UINT64 lba,
				   struct gpt_header *gh)
{
	EFI_STATUS ret;
	UINT32 crc, saved;

	ret = uefi_call_wrapper(disk->dio->ReadDisk, 5, disk->dio,
				disk->bio->Media->MediaId,
				disk->dio_offset + lba * (UINT64)disk->bio->Media->BlockSize,
				sizeof(*gh), gh);
	if (EFI_ERROR(ret))
		return ret;

	saved = gh->header_crc32;
	gh->header_crc32 = 0;
	ret = calculate_crc32(gh, sizeof(*gh), &crc);
	gh->header_crc32 = saved;
	if (EFI_ERROR(ret))
		return ret;

	return crc == saved ? EFI_SUCCESS : EFI_COMPROMISED_DATA;
}

static EFI_STATUS inst_validate_header(const struct gpt_header *gh,
				       UINT64 expected_my_lba,
				       UINT64 expected_alt_lba,
				       UINT64 last_block, UINT32 block_size,
				       BOOLEAN primary)
{
	UINT64 entries_blocks;

	if (CompareMem(gh->signature, EFI_PTAB_HEADER_ID, sizeof(gh->signature)))
		return EFI_NOT_FOUND;

	if (gh->revision < GPT_REVISION)
		return EFI_UNSUPPORTED;

	if (gh->size != sizeof(struct gpt_header))
		return EFI_UNSUPPORTED;

	if (gh->my_lba != expected_my_lba || gh->alternate_lba != expected_alt_lba)
		return EFI_COMPROMISED_DATA;

	if (!gh->number_of_entries || gh->number_of_entries > GPT_ENTRIES)
		return EFI_UNSUPPORTED;

	if (gh->size_of_entry != GPT_ENTRY_SIZE)
		return EFI_UNSUPPORTED;

	if (gh->first_usable_lba > gh->last_usable_lba)
		return EFI_COMPROMISED_DATA;

	if (gh->last_usable_lba >= last_block)
		return EFI_COMPROMISED_DATA;

	entries_blocks = DIV_ROUND_UP((UINT64)gh->number_of_entries *
				      gh->size_of_entry, block_size);

	if (primary) {
		if (gh->entries_lba < 2)
			return EFI_COMPROMISED_DATA;
		if (gh->entries_lba + entries_blocks > gh->first_usable_lba)
			return EFI_COMPROMISED_DATA;
	} else {
		if (gh->entries_lba + entries_blocks > gh->my_lba)
			return EFI_COMPROMISED_DATA;
		if (gh->entries_lba <= gh->last_usable_lba)
			return EFI_COMPROMISED_DATA;
	}

	return EFI_SUCCESS;
}

static EFI_STATUS inst_read_entries(struct gpt_disk *disk,
				    const struct gpt_header *gh,
				    struct gpt_partition *entries)
{
	EFI_STATUS ret;
	UINTN size = (UINTN)gh->number_of_entries * gh->size_of_entry;
	UINT32 crc;

	ret = uefi_call_wrapper(disk->dio->ReadDisk, 5, disk->dio,
				disk->bio->Media->MediaId,
				disk->dio_offset +
				gh->entries_lba * (UINT64)disk->bio->Media->BlockSize,
				size, entries);
	if (EFI_ERROR(ret))
		return ret;

	ret = calculate_crc32(entries, size, &crc);
	if (EFI_ERROR(ret))
		return ret;

	return crc == gh->entries_crc32 ? EFI_SUCCESS : EFI_COMPROMISED_DATA;
}

EFI_STATUS gpt_installer_bind(EFI_HANDLE handle)
{
	EFI_STATUS ret;
	struct gpt_header primary, backup;
	struct gpt_partition *entries = NULL, *backup_entries = NULL;
	UINT64 last_block;
	UINT32 block_size;
	UINTN entries_size;

	if (!handle)
		return EFI_INVALID_PARAMETER;

	if (bound_mode && bound_handle != handle)
		return EFI_ACCESS_DENIED;

	ZeroMem(&sdisk, sizeof(sdisk));
	pdisk = &sdisk;

	ret = inst_prepare_disk(handle, &sdisk);
	if (EFI_ERROR(ret))
		return ret;

	block_size = sdisk.bio->Media->BlockSize;
	last_block = sdisk.bio->Media->LastBlock;

	ret = inst_read_header(&sdisk, 1, &primary);
	if (EFI_ERROR(ret))
		return ret;

	ret = inst_validate_header(&primary, 1, last_block, last_block,
				       block_size, TRUE);
	if (EFI_ERROR(ret))
		return ret;

	ret = inst_read_header(&sdisk, last_block, &backup);
	if (EFI_ERROR(ret))
		return ret;

	ret = inst_validate_header(&backup, last_block, 1, last_block,
				       block_size, FALSE);
	if (EFI_ERROR(ret))
		return ret;

	/* The position fields legitimately differ between the two headers,
	   only the content fields must match. */
	if (CompareGuid(&primary.disk_uuid, &backup.disk_uuid) ||
	    primary.first_usable_lba != backup.first_usable_lba ||
	    primary.last_usable_lba != backup.last_usable_lba ||
	    primary.number_of_entries != backup.number_of_entries ||
	    primary.size_of_entry != backup.size_of_entry ||
	    primary.entries_crc32 != backup.entries_crc32)
		return EFI_COMPROMISED_DATA;

	entries_size = (UINTN)primary.number_of_entries * primary.size_of_entry;

	entries = AllocateZeroPool(entries_size);
	backup_entries = AllocateZeroPool(entries_size);
	if (!entries || !backup_entries) {
		ret = EFI_OUT_OF_RESOURCES;
		goto out;
	}

	ret = inst_read_entries(&sdisk, &primary, entries);
	if (EFI_ERROR(ret))
		goto out;

	ret = inst_read_entries(&sdisk, &backup, backup_entries);
	if (EFI_ERROR(ret))
		goto out;

	if (CompareMem(entries, backup_entries, entries_size)) {
		ret = EFI_COMPROMISED_DATA;
		goto out;
	}

	if (!bound_path) {
		bound_path = DuplicateDevicePath(DevicePathFromHandle(handle));
		if (!bound_path) {
			ret = EFI_OUT_OF_RESOURCES;
			goto out;
		}
	}

	CopyMem(&sdisk.gpt_hd, &primary, sizeof(primary));
	ZeroMem(sdisk.partitions, sizeof(sdisk.partitions));
	CopyMem(sdisk.partitions, entries, entries_size);
	sdisk.handle = handle;
	sdisk.log_unit = LOGICAL_UNIT_USER;
	CopyMem(&bound_backup_hdr, &backup, sizeof(backup));

	bound_handle = handle;
	bound_mode = TRUE;

out:
	if (entries)
		FreePool(entries);
	if (backup_entries)
		FreePool(backup_entries);

	return ret;
}

void gpt_installer_unbind(void)
{
	if (bound_path) {
		FreePool(bound_path);
		bound_path = NULL;
	}

	bound_handle = NULL;
	bound_mode = FALSE;
	ZeroMem(&bound_backup_hdr, sizeof(bound_backup_hdr));

	gpt_free_cache();
}

BOOLEAN gpt_installer_is_bound(void)
{
	return bound_mode;
}

EFI_STATUS gpt_installer_snapshot(struct gpt_header *hdr,
				  struct gpt_partition *entries,
				  UINTN entries_max, UINTN *nb_entries)
{
	UINTN size;

	if (!bound_mode || !sdisk.dio)
		return EFI_NOT_READY;

	if (!hdr || !entries || !nb_entries)
		return EFI_INVALID_PARAMETER;

	if (entries_max < sdisk.gpt_hd.number_of_entries)
		return EFI_BUFFER_TOO_SMALL;

	CopyMem(hdr, &sdisk.gpt_hd, sizeof(*hdr));

	size = (UINTN)sdisk.gpt_hd.number_of_entries * sizeof(struct gpt_partition);
	CopyMem(entries, sdisk.partitions, size);
	*nb_entries = sdisk.gpt_hd.number_of_entries;

	return EFI_SUCCESS;
}

EFI_STATUS gpt_installer_backup_header(struct gpt_header *hdr)
{
	if (!bound_mode)
		return EFI_NOT_READY;

	if (!hdr)
		return EFI_INVALID_PARAMETER;

	CopyMem(hdr, &bound_backup_hdr, sizeof(*hdr));

	return EFI_SUCCESS;
}

static BOOLEAN inst_name_matches(const CHAR16 *entry_name, const CHAR16 *label)
{
	if (!StrCmp(entry_name, label))
		return TRUE;

	/* userdata and data are aliases of each other. */
	if (!StrCmp(label, L"userdata") && !StrCmp(entry_name, L"data"))
		return TRUE;
	if (!StrCmp(label, L"data") && !StrCmp(entry_name, L"userdata"))
		return TRUE;

	return FALSE;
}

static BOOLEAN inst_label_conflict(struct gpt_partition *entries, UINTN nb,
				   const CHAR16 *label)
{
	UINTN i, len;
	CHAR16 prefixed[GPT_NAME_LEN];

	len = StrLen(label);

	for (i = 0; i < nb; i++) {
		if (!CompareGuid(&entries[i].type, &NullGuid))
			continue;

		if (inst_name_matches(entries[i].name, label))
			return TRUE;

		if (len + ARRAY_SIZE(ANDROID_PREFIX) <= ARRAY_SIZE(prefixed)) {
			CopyMem(prefixed, ANDROID_PREFIX,
				sizeof(ANDROID_PREFIX) - sizeof(CHAR16));
			CopyMem(&prefixed[ARRAY_SIZE(ANDROID_PREFIX) - 1], label,
				(len + 1) * sizeof(CHAR16));
			if (!StrCmp(entries[i].name, prefixed))
				return TRUE;
		}
	}

	return FALSE;
}

static BOOLEAN inst_guid_used(struct gpt_partition *entries, UINTN nb,
			      EFI_GUID *guid)
{
	UINTN i;

	for (i = 0; i < nb; i++)
		if (CompareGuid(&entries[i].type, &NullGuid) &&
		    !CompareGuid(&entries[i].unique, guid))
			return TRUE;

	return FALSE;
}

static EFI_STATUS inst_new_guid(struct gpt_partition *entries, UINTN nb,
				EFI_GUID *guid)
{
	EFI_STATUS ret;
	UINTN attempt;

	for (attempt = 0; attempt < 16; attempt++) {
		ret = generate_random_numbers((CHAR8 *)guid, sizeof(*guid));
		if (EFI_ERROR(ret))
			return ret;

		if (!CompareGuid(guid, &NullGuid))
			continue;

		if (!inst_guid_used(entries, nb, guid))
			return EFI_SUCCESS;
	}

	return EFI_OUT_OF_RESOURCES;
}

static EFI_STATUS inst_write_table(struct gpt_disk *disk,
				   const struct gpt_header *gh,
				   const struct gpt_partition *entries)
{
	EFI_STATUS ret;
	UINT64 entries_offset, header_offset, entries_size;

	entries_size = (UINT64)gh->number_of_entries * gh->size_of_entry;
	header_offset = gh->my_lba * (UINT64)disk->bio->Media->BlockSize;
	entries_offset = gh->entries_lba * (UINT64)disk->bio->Media->BlockSize;

	/* Write the entries first: a torn write then leaves the header CRC
	   mismatched instead of pointing at a half written array. */
	ret = installer_guard_check_io(disk->handle, disk->bio,
				       disk->dio_offset + entries_offset,
				       entries_size);
	if (EFI_ERROR(ret))
		return ret;

	ret = uefi_call_wrapper(disk->dio->WriteDisk, 5, disk->dio,
				disk->bio->Media->MediaId,
				disk->dio_offset + entries_offset,
				entries_size, (VOID *)entries);
	if (EFI_ERROR(ret)) {
		error(L"Couldn't write GPT entries array");
		return ret;
	}

	ret = installer_guard_check_io(disk->handle, disk->bio,
				       disk->dio_offset + header_offset,
				       sizeof(struct gpt_header));
	if (EFI_ERROR(ret))
		return ret;

	ret = uefi_call_wrapper(disk->dio->WriteDisk, 5, disk->dio,
				disk->bio->Media->MediaId,
				disk->dio_offset + header_offset,
				sizeof(struct gpt_header), (VOID *)gh);
	if (EFI_ERROR(ret))
		error(L"Couldn't write GPT header");

	return ret;
}

static EFI_STATUS inst_verify_table(struct gpt_disk *disk,
				    const struct gpt_header *gh,
				    const struct gpt_partition *entries)
{
	EFI_STATUS ret;
	struct gpt_header read_hdr;
	struct gpt_partition *read_entries;
	UINTN size = (UINTN)gh->number_of_entries * gh->size_of_entry;

	read_entries = AllocateZeroPool(size);
	if (!read_entries)
		return EFI_OUT_OF_RESOURCES;

	ret = inst_read_header(disk, gh->my_lba, &read_hdr);
	if (EFI_ERROR(ret))
		goto out;

	ret = inst_read_entries(disk, &read_hdr, read_entries);
	if (EFI_ERROR(ret))
		goto out;

	if (CompareMem(&read_hdr, gh, sizeof(*gh)) ||
	    CompareMem(read_entries, entries, size))
		ret = EFI_COMPROMISED_DATA;

out:
	FreePool(read_entries);

	return ret;
}

/*
 * Append the template partitions inside [start_lba, end_lba) without
 * touching any existing entry, the protective MBR or the disk GUID.
 */
EFI_STATUS gpt_installer_append(const struct gpt_bin_part *gbp, UINTN part_count,
				UINT64 start_lba, UINT64 end_lba)
{
	EFI_STATUS ret;
	struct gpt_partition *orig = NULL, *new_entries = NULL;
	struct gpt_header primary, backup;
	UINTN i, j, nb_entries, entries_size, free_slots = 0, data_index = 0;
	UINT64 fixed_blocks = 0, data_blocks, blocks, cursor, lba_per_mib;
	UINT32 crc;
	BOOLEAN have_data = FALSE;

	if (!bound_mode || !sdisk.dio)
		return EFI_NOT_READY;

	if (!gbp || !part_count || end_lba <= start_lba)
		return EFI_INVALID_PARAMETER;

	if (start_lba < sdisk.gpt_hd.first_usable_lba ||
	    end_lba - 1 > sdisk.gpt_hd.last_usable_lba)
		return EFI_INVALID_PARAMETER;

	nb_entries = sdisk.gpt_hd.number_of_entries;
	if (part_count > nb_entries)
		return EFI_INVALID_PARAMETER;

	lba_per_mib = MiB / sdisk.bio->Media->BlockSize;
	if (!lba_per_mib)
		return EFI_UNSUPPORTED;

	/* Template validation: exactly one partition has a -1 length and
	   every other length must be positive. */
	for (i = 0; i < part_count; i++) {
		if (gbp[i].length == -1) {
			if (have_data)
				return EFI_INVALID_PARAMETER;
			have_data = TRUE;
			data_index = i;
			continue;
		}

		if (gbp[i].length <= 0)
			return EFI_INVALID_PARAMETER;

		fixed_blocks += (UINT64)gbp[i].length * lba_per_mib;
	}

	if (!have_data)
		return EFI_INVALID_PARAMETER;

	if (fixed_blocks >= end_lba - start_lba)
		return EFI_INVALID_PARAMETER;

	data_blocks = (end_lba - start_lba) - fixed_blocks;

	/* end_lba is exclusive, while GPT ending_lba is inclusive. */
	for (i = 0; i < nb_entries; i++) {
		if (!CompareGuid(&sdisk.partitions[i].type, &NullGuid)) {
			free_slots++;
			continue;
		}
		if (sdisk.partitions[i].starting_lba < end_lba &&
		    sdisk.partitions[i].ending_lba >= start_lba)
			return EFI_ACCESS_DENIED;
	}

	if (free_slots < part_count)
		return EFI_OUT_OF_RESOURCES;

	for (i = 0; i < part_count; i++)
		if (inst_label_conflict(sdisk.partitions, nb_entries, gbp[i].label))
			return EFI_INVALID_PARAMETER;

	entries_size = nb_entries * sizeof(struct gpt_partition);

	orig = AllocateZeroPool(entries_size);
	new_entries = AllocateZeroPool(entries_size);
	if (!orig || !new_entries) {
		ret = EFI_OUT_OF_RESOURCES;
		goto out;
	}

	CopyMem(orig, sdisk.partitions, entries_size);
	CopyMem(new_entries, sdisk.partitions, entries_size);

	cursor = start_lba;
	j = 0;

	for (i = 0; i < part_count; i++) {
		while (j < nb_entries &&
		       CompareGuid(&new_entries[j].type, &NullGuid))
			j++;

		if (j >= nb_entries) {
			ret = EFI_OUT_OF_RESOURCES;
			goto out;
		}

		blocks = (i == data_index) ? data_blocks :
			(UINT64)gbp[i].length * lba_per_mib;

		if (!blocks || blocks > end_lba - cursor) {
			ret = EFI_INVALID_PARAMETER;
			goto out;
		}

		/* Keep the slot unused until the GUID has passed the duplicate check. */
		ret = inst_new_guid(new_entries, nb_entries, &new_entries[j].unique);
		if (EFI_ERROR(ret))
			goto out;

		CopyMem(new_entries[j].name, gbp[i].label, sizeof(new_entries[j].name));
		CopyMem(&new_entries[j].type, &gbp[i].type, sizeof(EFI_GUID));
		new_entries[j].starting_lba = cursor;
		new_entries[j].ending_lba = cursor + blocks - 1;
		new_entries[j].attrs.whole = 0;

		cursor += blocks;
		j++;
	}

	if (cursor != end_lba) {
		ret = EFI_INVALID_PARAMETER;
		goto out;
	}

	/* Every previously used entry must be byte for byte identical. */
	for (i = 0; i < nb_entries; i++) {
		if (!CompareGuid(&orig[i].type, &NullGuid))
			continue;

		if (CompareMem(&orig[i], &new_entries[i], sizeof(*orig))) {
			ret = EFI_COMPROMISED_DATA;
			goto out;
		}
	}

	ret = calculate_crc32(new_entries,
			      (UINTN)nb_entries * sdisk.gpt_hd.size_of_entry, &crc);
	if (EFI_ERROR(ret))
		goto out;

	CopyMem(&primary, &sdisk.gpt_hd, sizeof(primary));
	primary.entries_crc32 = crc;
	ret = set_header_crc32(&primary);
	if (EFI_ERROR(ret))
		goto out;

	CopyMem(&backup, &bound_backup_hdr, sizeof(backup));
	backup.entries_crc32 = crc;
	ret = set_header_crc32(&backup);
	if (EFI_ERROR(ret))
		goto out;

	/* Backup copy first, then the primary table. */
	ret = inst_write_table(&sdisk, &backup, new_entries);
	if (EFI_ERROR(ret))
		goto out;

	ret = uefi_call_wrapper(sdisk.bio->FlushBlocks, 1, sdisk.bio);
	if (EFI_ERROR(ret))
		goto out;

	ret = inst_verify_table(&sdisk, &backup, new_entries);
	if (EFI_ERROR(ret))
		goto out;

	ret = inst_write_table(&sdisk, &primary, new_entries);
	if (EFI_ERROR(ret))
		goto out;

	ret = uefi_call_wrapper(sdisk.bio->FlushBlocks, 1, sdisk.bio);
	if (EFI_ERROR(ret))
		goto out;

	ret = inst_verify_table(&sdisk, &primary, new_entries);
	if (EFI_ERROR(ret))
		goto out;

	CopyMem(&sdisk.gpt_hd, &primary, sizeof(primary));
	CopyMem(sdisk.partitions, new_entries, entries_size);
	CopyMem(&bound_backup_hdr, &backup, sizeof(backup));

	/* Let the firmware re-enumerate the partition handles; the next
	   cache access strictly re-validates the bound disk. */
	ret = gpt_refresh();

out:
	if (orig)
		FreePool(orig);
	if (new_entries)
		FreePool(new_entries);

	return ret;
}

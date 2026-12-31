/*
 * Copyright (c) 2015, Intel Corporation
 * All rights reserved.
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
 * This file defines bootlogic data structures, try to keep it without
 * any external definitions in order to ease export of it.
 */

#ifndef _STORAGE_H_
#define _STORAGE_H_

#include <efi.h>
#include "timer.h"

enum storage_type {
	STORAGE_EMMC,
	STORAGE_UFS,
	STORAGE_SDCARD,
	STORAGE_SATA,
	STORAGE_NVME,
	STORAGE_VIRTUAL,
#ifdef USB_STORAGE
	STORAGE_USB,
#endif
	STORAGE_GENERAL_BLOCK,
	STORAGE_ALL,
};

typedef enum {
	LOGICAL_UNIT_USER,
	LOGICAL_UNIT_FACTORY,
} logical_unit_t;

#define UFS_DEFAULT_USER_LUN	0
#define UFS_DEFAULT_FACTORY_LUN	3
#define UFS_MAX_LUN		7

/* It is faster to erase multiple block at once */
#define N_BLOCK (4096)

struct storage {
	EFI_STATUS (*erase_blocks)(EFI_HANDLE handle, EFI_BLOCK_IO *bio, EFI_LBA start, EFI_LBA end);
	EFI_STATUS (*check_logical_unit)(EFI_DEVICE_PATH *p, logical_unit_t log_unit);
	EFI_STATUS (*get_erase_block_size)(EFI_HANDLE handle, UINTN *erase_blk_size);
	EFI_STATUS (*set_logical_unit)(UINT64 user_lun,UINT64 factory_lun);
	BOOLEAN (*probe)(EFI_DEVICE_PATH *p);
	const CHAR16 *name;
};

#define STORAGE(X) storage_##X

BOOLEAN is_same_device(EFI_DEVICE_PATH *p, EFI_DEVICE_PATH *e);
EFI_STATUS identify_boot_device(enum storage_type filter);
PCI_DEVICE_PATH *get_boot_device(void);
const char* get_boot_device_var(void);
EFI_HANDLE get_boot_device_handle(void);
EFI_STATUS get_boot_device_type(enum storage_type *type);
EFI_STATUS storage_set_boot_device(EFI_HANDLE device);
EFI_STATUS storage_check_logical_unit(EFI_DEVICE_PATH *p, logical_unit_t log_unit);
EFI_STATUS storage_erase_blocks(EFI_HANDLE handle, EFI_BLOCK_IO *bio, EFI_LBA start, EFI_LBA end);
EFI_STATUS storage_get_erase_block_size(UINTN *erase_blk_size);
EFI_STATUS fill_with(EFI_BLOCK_IO *bio, EFI_LBA start, EFI_LBA end,
		     VOID *pattern, UINTN pattern_blocks);
EFI_STATUS fill_zero(EFI_BLOCK_IO *bio, EFI_LBA start, EFI_LBA end);
BOOLEAN is_cur_storage_ufs(void);
EFI_STATUS get_logical_block_size(UINTN *logical_blk_size);
BOOLEAN is_live_boot(void);
BOOLEAN is_boot_device_virtual(void);
EFI_STATUS set_logical_unit(UINT64 user_lun, UINT64 factory_lun);
void print_progress(EFI_LBA done, EFI_LBA total, uint32_t sec, uint32_t *prev_sec, uint32_t *prev);
void set_exclude_device(EFI_HANDLE device);
EFI_DEVICE_PATH *get_exclude_device(void);
uint32_t get_bootdev_diskbus();


/*
 * Installer helpers.
 *
 * These entry points are only used by the Zendroid installer session.  They
 * never change the meaning of the generic storage probing: installer_is_nvme()
 * simply reuses the very same probe that is registered for STORAGE_NVME.
 */
BOOLEAN installer_is_nvme(EFI_DEVICE_PATH *path);
EFI_STATUS nvme_get_namespace_id(EFI_DEVICE_PATH *path, UINT32 *nsid);
EFI_STATUS nvme_get_disk_info(EFI_DEVICE_PATH *path, CHAR8 *model, UINTN model_size,
			      CHAR8 *serial, UINTN serial_size);

/*
 * Installer session write guard.
 *
 * The guard is disabled by default and every check below is a no-op, so the
 * regular boot path is not affected.  An installer session binds exactly one
 * disk and then restricts every write to a list of pre-validated byte ranges.
 */
enum installer_guard_phase {
	INSTALLER_GUARD_OFF = 0,	/* guard disabled (default) */
	INSTALLER_GUARD_DENY_ALL,	/* session active, no write allowed */
	INSTALLER_GUARD_GPT_META,	/* only pre-validated GPT metadata */
	INSTALLER_GUARD_GPT_RECREATE,	/* whole disk: GPT metadata + MBR */
	INSTALLER_GUARD_PARTITIONS,	/* only the partitions of this session */
};

void installer_guard_reset(void);
EFI_STATUS installer_guard_bind(EFI_HANDLE handle, EFI_BLOCK_IO *bio);
void installer_guard_set_phase(enum installer_guard_phase phase);
enum installer_guard_phase installer_guard_get_phase(void);
BOOLEAN installer_guard_active(void);
BOOLEAN installer_guard_is_bound(EFI_HANDLE handle);
BOOLEAN installer_guard_is_bound_path(EFI_DEVICE_PATH *path);
EFI_STATUS installer_guard_allow_range(UINT64 start, UINT64 end);
void installer_guard_clear_ranges(void);
EFI_STATUS installer_guard_allow_label(const CHAR16 *label);
BOOLEAN installer_guard_label_allowed(const CHAR16 *label);
BOOLEAN installer_guard_label_allowed_a(const CHAR8 *label);
EFI_STATUS installer_guard_check_io(EFI_HANDLE handle, EFI_BLOCK_IO *bio,
				    UINT64 offset, UINT64 len);
EFI_STATUS installer_guard_check_lba(EFI_HANDLE handle, EFI_BLOCK_IO *bio,
				     EFI_LBA start, EFI_LBA end_inclusive);

#endif	/* _STORAGE_H_ */

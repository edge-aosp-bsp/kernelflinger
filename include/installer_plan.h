/*
 * Copyright (c) 2026, Zendroid
 * All rights reserved.
 *
 * Zendroid 16 installer V2: candidate disks, free regions, template,
 * installation plan and session state.
 *
 * Nothing in this file is used by the regular boot path.
 */

#ifndef _INSTALLER_PLAN_H_
#define _INSTALLER_PLAN_H_

#include <efi.h>
#include <efilib.h>
#include "gpt.h"
#include "gpt_bin.h"

#define INSTALLER_GIB			(1024ULL * 1024 * 1024)
#define INSTALLER_MIB			(1024ULL * 1024)

/* A free region must be strictly larger than 64 GiB. */
#define INSTALLER_MIN_REGION_BYTES	(64ULL * INSTALLER_GIB)
/* A whole disk must be at least 64 GiB. */
#define INSTALLER_MIN_DISK_BYTES	(64ULL * INSTALLER_GIB)

#define INSTALLER_MAX_DISKS		16
#define INSTALLER_MAX_REGIONS		64
#define INSTALLER_MAX_TEMPLATE		64
#define INSTALLER_MAX_NEW_PARTS		64
#define INSTALLER_MAX_COMMANDS		256

#define INSTALLER_MODEL_LEN		41
#define INSTALLER_SERIAL_LEN		21

#define INSTALLER_TEMPLATE_FILE		L"gpt.bin"
#define INSTALLER_BATCH_FILE		L"installer.cmd"

enum installer_mode {
	INSTALLER_MODE_NONE = 0,
	INSTALLER_MODE_REGION,
	INSTALLER_MODE_WHOLE_DISK,
};

enum installer_phase {
	INSTALLER_PHASE_IDLE = 0,
	INSTALLER_PHASE_PREVIEW,
	INSTALLER_PHASE_CONFIRM,
	INSTALLER_PHASE_PRECHECK,
	INSTALLER_PHASE_WRITING,
	INSTALLER_PHASE_DONE,
	INSTALLER_PHASE_FAILED,
};

struct installer_disk {
	EFI_HANDLE handle;
	EFI_DEVICE_PATH *path;		/* owned copy of the full device path */
	EFI_BLOCK_IO *bio;
	EFI_DISK_IO *dio;
	UINT32 media_id;
	UINT32 block_size;
	EFI_LBA last_block;
	UINT32 nsid;
	CHAR8 model[INSTALLER_MODEL_LEN];
	CHAR8 serial[INSTALLER_SERIAL_LEN];
	UINT64 capacity_bytes;

	BOOLEAN gpt_loaded;
	struct gpt_header hdr;
	struct gpt_partition *entries;	/* hdr.number_of_entries entries */
	UINTN nb_entries;
};

struct installer_region {
	UINT64 start_lba;	/* inclusive */
	UINT64 end_lba;		/* exclusive */
	UINT64 bytes;
	BOOLEAN eligible;
};

struct installer_new_part {
	CHAR16 label[GPT_NAME_LEN];
	EFI_GUID type;
	EFI_GUID unique;
	UINT64 start_lba;	/* inclusive */
	UINT64 end_lba;		/* exclusive */
	UINT64 bytes;
	UINT64 size_mib;
};

struct installer_plan {
	enum installer_mode mode;
	enum installer_phase phase;
	UINT32 session;
	BOOLEAN write_started;

	struct installer_disk disk;

	UINTN region_nb;
	struct installer_region regions[INSTALLER_MAX_REGIONS];
	UINTN selected_region;

	UINTN template_nb;
	struct gpt_bin_part template_parts[INSTALLER_MAX_TEMPLATE];
	UINT64 template_fixed_mib;

	UINTN new_part_nb;
	struct installer_new_part new_parts[INSTALLER_MAX_NEW_PARTS];
	UINT64 new_region_start_lba;
	UINT64 new_region_end_lba;	/* exclusive */
	UINT64 new_region_bytes;
	UINT64 userdata_mib;

	BOOLEAN erase_confirm_1;
	BOOLEAN erase_confirm_2;
	BOOLEAN region_confirmed;

	CHAR8 last_error[160];
};

/* Candidate enumeration. */
EFI_STATUS installer_scan_disks(EFI_HANDLE source_handle);
UINTN installer_disk_count(void);
struct installer_disk *installer_disk_get(UINTN index);
struct installer_disk *installer_disks(void);
void installer_disks_free(void);

/* GPT and free regions. */
EFI_STATUS installer_disk_load_gpt(struct installer_disk *disk);
void installer_disk_free_gpt(struct installer_disk *disk);
EFI_STATUS installer_scan_regions(struct installer_disk *disk,
				  struct installer_region *regions,
				  UINTN *region_nb);

/* Template (gpt.bin on the installation media). */
EFI_STATUS installer_load_template(EFI_FILE_IO_INTERFACE *io,
				   struct gpt_bin_part *parts, UINTN *part_nb,
				   UINT64 *fixed_mib);

/* Plan. */
void installer_plan_reset(struct installer_plan *plan);
void installer_plan_free(struct installer_plan *plan);
EFI_STATUS installer_plan_attach_disk(struct installer_plan *plan,
				      struct installer_disk *disk);
EFI_STATUS installer_plan_build_region(struct installer_plan *plan,
				       UINTN region_index);
EFI_STATUS installer_plan_build_whole_disk(struct installer_plan *plan);
EFI_STATUS installer_plan_precheck(struct installer_plan *plan,
				   EFI_FILE_IO_INTERFACE *io);

/* Session write guard. */
EFI_STATUS installer_plan_guard_begin(struct installer_plan *plan);
EFI_STATUS installer_plan_guard_allow_gpt_meta(struct installer_plan *plan);
EFI_STATUS installer_plan_guard_allow_partitions(struct installer_plan *plan);
void installer_plan_guard_revoke(struct installer_plan *plan);

/*
 * Command review.  The very same function is used by the pre-check (which
 * reviews the whole installer.cmd in memory) and by the execution stage
 * (which only queues the commands the plan authorizes).
 */
enum installer_cmd_verdict {
	INSTALLER_CMD_OK = 0,
	INSTALLER_CMD_SKIP,	/* authorized but deliberately not executed */
	INSTALLER_CMD_REJECT,
};

enum installer_cmd_verdict installer_plan_check_command(struct installer_plan *plan,
							INTN argc, CHAR8 **argv,
							EFI_FILE_IO_INTERFACE *io,
							CHAR8 *err, UINTN err_size);

/* Helpers shared with the menu. */
const CHAR16 *installer_plan_mode_string(const struct installer_plan *plan);
BOOLEAN installer_plan_has_eligible_region(const struct installer_plan *plan);
BOOLEAN installer_plan_disk_big_enough(const struct installer_plan *plan);
UINTN installer_plan_free_entries(const struct installer_plan *plan);

#endif	/* _INSTALLER_PLAN_H_ */

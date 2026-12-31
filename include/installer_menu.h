/*
 * Copyright (c) 2026, Zendroid
 * All rights reserved.
 *
 * Zendroid 16 installer V2: plain text user interface.
 *
 * The installer only uses the UEFI simple text console: no graphical mode,
 * no timeout and no automatic confirmation.
 */

#ifndef _INSTALLER_MENU_H_
#define _INSTALLER_MENU_H_

#include <efi.h>
#include <efilib.h>
#include "installer_plan.h"

struct installer_key {
	BOOLEAN valid;
	CHAR16 ch;
	BOOLEAN escape;
	BOOLEAN enter;
	BOOLEAN backspace;
	BOOLEAN page_up;
	BOOLEAN page_down;
};

EFI_STATUS installer_menu_init(void);
void installer_menu_begin_screen(void);
EFI_STATUS installer_menu_wait_key(struct installer_key *key);
EFI_STATUS installer_menu_read_line(CHAR16 *buf, UINTN size, BOOLEAN *escape);
EFI_STATUS installer_menu_read_number(UINTN *value, BOOLEAN *escape);

void installer_menu_show_no_disk(BOOLEAN have_candidates);
void installer_menu_show_disks(const struct installer_disk *disks, UINTN nb);
UINTN installer_menu_show_main(const struct installer_plan *plan, UINTN page);
void installer_menu_show_region_confirm(const struct installer_plan *plan);
void installer_menu_show_erase_confirm_1(const struct installer_plan *plan);
void installer_menu_show_erase_confirm_2(const struct installer_plan *plan);
void installer_menu_show_error(const CHAR8 *title, const CHAR8 *detail,
			       const CHAR8 *hint);
void installer_menu_show_done(const struct installer_plan *plan);

#endif	/* _INSTALLER_MENU_H_ */

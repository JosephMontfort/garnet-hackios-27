/* Part of the loader (included by loader.c, not compiled alone): safe zero-GPT-write pre-boot menu. */
/*
 * Zero-GPT-write rule:
 *   Never read/modify/write LUN 4 (sde) GPT from UEFI. Returning from Slot B (iOS)
 *   to Slot A (Android) is done safely via Fastboot:
 *     fastboot set_active a && fastboot reboot
 */
static void
dualboot_reboot_to_fastboot(void)
{
	static uint16_t bootloader_arg[] = u"bootloader";

	print("dualboot: flushing log and rebooting (hold Vol Down for Fastboot)...\n");
	flush_log();
	ST->rt->reset_system(1 /* EfiResetWarm */, 0, sizeof(bootloader_arg), bootloader_arg);
	reboot();
}

static void
dualboot_draw_menu(int sel, int secs)
{
	console_attribute(EFI_TEXT_ATTRIBUTE(EFI_TEXT_LIGHTCYAN, EFI_TEXT_BLACK));
	print("\n=== HakiOS Garnet Dual-Boot Menu (Safe No-GPT Mode) ===\n");
	console_attribute(EFI_TEXT_ATTRIBUTE(sel == 0 ? EFI_TEXT_YELLOW : EFI_TEXT_LIGHTGRAY, EFI_TEXT_BLACK));
	print("  %s [1] Boot iOS 27 (DSU)\n", sel == 0 ? ">" : " ");
	console_attribute(EFI_TEXT_ATTRIBUTE(sel == 1 ? EFI_TEXT_YELLOW : EFI_TEXT_LIGHTGRAY, EFI_TEXT_BLACK));
	print("  %s [2] Reboot to Fastboot (Return to Android Slot A)\n", sel == 1 ? ">" : " ");
	console_attribute(EFI_TEXT_ATTRIBUTE(EFI_TEXT_LIGHTGRAY, EFI_TEXT_BLACK));
	if (sel == 0) {
		print("\nVol Up: Boot iOS now  |  Vol Down: Fastboot/Android  |  U: USB xl\n");
		print("Auto-booting iOS 27 in %d s...\n", (uint64_t)secs);
	} else {
		print("\nTo return to Android (Slot A):\n");
		print("  1. Press Vol Down again (or Power) to reboot while holding Vol Down\n");
		print("  2. Run from host Termux OTG:  fastboot set_active a && fastboot reboot\n");
		print("Confirm within %d s, or press Vol Up to cancel.\n", (uint64_t)secs);
	}
}

static void
dualboot_menu(void)
{
	efi_input_key key;
	int sel = 0, secs = 5, ticks = 0;

	if (ST->con_in == NULL || ST->con_in->read_key_stroke == NULL) {
		return;
	}
	while (!EFI_ERROR(ST->con_in->read_key_stroke(ST->con_in, &key))) {
		/* drain stale key presses */
	}
	dualboot_draw_menu(sel, secs);
	while (secs > 0) {
		wdt_pet();
		if (!EFI_ERROR(ST->con_in->read_key_stroke(ST->con_in, &key))) {
			uint16_t sc = key.scan_code;
			uint16_t ch = key.unicode_char;

			if (ch == 'u' || ch == 'U') {
				print("dualboot: entering USB xl recovery...\n");
				if (usb_start()) {
					flush_log();
					usb_command_loop();
				}
				return;
			}
			if (sc == 0x01 || ch == '1' || ch == 'i' || ch == 'I') {
				if (sel == 0) {
					print("dualboot: booting iOS 27 (DSU)...\n");
					return;
				}
				sel = 0;
				secs = 5;
				ticks = 0;
				dualboot_draw_menu(sel, secs);
				continue;
			}
			if (sc == 0x02 || ch == '2' || ch == 'a' || ch == 'A') {
				if (sel == 1) {
					dualboot_reboot_to_fastboot();
					continue;
				}
				sel = 1;
				secs = 5;
				ticks = 0;
				dualboot_draw_menu(sel, secs);
				continue;
			}
			if (sc == 0x102 || sc == 0x17 || ch == '\r' || ch == '\n' || ch == ' ') {
				if (sel == 0) {
					print("dualboot: booting iOS 27 (DSU)...\n");
					return;
				}
				dualboot_reboot_to_fastboot();
				continue;
			}
		}
		BS->stall(100000);
		if (++ticks >= 10) {
			ticks = 0;
			secs--;
			if (secs > 0) {
				print("... %d s\n", (uint64_t)secs);
			} else if (sel == 1) {
				print("dualboot: Fastboot confirmation timed out; returning to iOS option.\n");
				sel = 0;
				secs = 5;
				dualboot_draw_menu(sel, secs);
			}
		}
	}
	print("dualboot: auto-booting iOS 27 (DSU)...\n");
}

static void
dualboot_post_kernel_pause(void)
{
	efi_input_key key;

	print("\nKernel returned. Rebooting in 5 s (Vol Down: Fastboot/Android, U: USB xl)...\n");
	for (int t = 0; t < 50; t++) {
		wdt_pet();
		if (ST->con_in != NULL && ST->con_in->read_key_stroke != NULL &&
		    !EFI_ERROR(ST->con_in->read_key_stroke(ST->con_in, &key))) {
			uint16_t sc = key.scan_code;
			uint16_t ch = key.unicode_char;

			if (ch == 'u' || ch == 'U') {
				if (usb_start()) {
					flush_log();
					usb_command_loop();
				}
				return;
			}
			if (sc == 0x02 || ch == '2' || ch == 'a' || ch == 'A') {
				dualboot_reboot_to_fastboot();
				return;
			}
		}
		BS->stall(100000);
	}
}

# Experimental Archer T2U radio

Apply docs/archer-radio.patch with git apply in https://github.com/khy1414khy/WinDrop at 45a25904e599caec3cc8c39058e9fcad154f018f (GPL-2.0-only, modified 2026-12-14). Build with cargo build --release --locked --bin windfall-t2u --bin ArcherSetup. Put windfall-t2u.exe beside Windfall and use --t2u. Only simulated transfers verified. Use ArcherSetup.exe --check for read-only detection. Switching drivers requires administrator privileges and disables normal Wi-Fi on the USB adapter until restored.

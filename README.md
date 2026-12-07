# HP Victus Battery Charge Limiter

A Linux kernel driver for my HP Victus by HP Gaming Laptop 15-fa1xxx that automatically limits battery charging to 85% to preserve battery health.

> **⚠️ Personal Project Disclaimer**  
> This is a personal project created with AI assistance for a specific HP Victus laptop.
> It is tested on one specific machine (Board 8BB1, BIOS F.23) and may not work on other hardware.
> This project is provided as-is, with no support or compatibility guarantees.
> Use at your own risk.

**Driver Language:** C

## Overview

This driver monitors your battery level and automatically stops charging at 85%, resuming at 80%. It runs entirely in kernel space with a simple systemd service to load it at boot.

**Hardware Compatibility:**
- **Tested on:** HP Victus by HP Gaming Laptop 15-fa1xxx (Board 8BB1, BIOS F.23)
- **May work on:** Other HP Victus models using SBCO/GBCO ACPI interface

## How It Works

The driver:
1. Calls ACPI methods `\_SB.WMID.SBCO` and `\_SB.WMID.GBCO` directly from kernel space
2. Monitors battery capacity via the power supply subsystem
3. When capacity ≥ 85% on AC: Sets **inhibit mode** (stops charging, white LED)
4. When capacity ≤ 80% on AC: Sets **auto mode** (resumes charging)
5. Responds immediately to `ADP1` power-supply change events when available
6. Keeps a 10-second periodic check for battery-capacity changes and as a fallback
7. On module unload: Restores Auto only when battery capacity is valid

## Battery-Read Failure Behavior

If battery capacity cannot be read or is outside the valid 0–100% range, the
driver makes no charging-mode change and retries on its next check. Before any
mode write, it also refuses the write if GBCO explicitly reports that no
battery is present. On module unload, it restores Auto only when capacity is
valid; otherwise it leaves the firmware mode unchanged.

## Features

- ✅ Pure kernel driver (no userspace daemon)
- ✅ DKMS support (auto-rebuilds on kernel updates)
- ✅ Auto-loads on boot via systemd service
- ✅ Configurable via `/etc/modprobe.d/` (no recompilation needed)
- ✅ Preserves battery by limiting charge cycles
- ✅ Controls the charging LED (white when inhibiting)
- ✅ Event-driven response to AC adapter changes, with periodic polling retained

## Installation

### Quick Install (Arch Linux)

The PKGBUILD lives outside this repo and fetches the source from GitHub. With it in the current directory:

```bash
makepkg -si
```

This installs the DKMS sources and the systemd unit. Then enable it:

```bash
sudo systemctl enable --now victus-battery-limiter.service
```

### Manual Installation

```bash
# Install dependencies (DKMS will handle kernel headers automatically)
sudo pacman -S dkms

# Build the module
cd driver/
make

# Test load (optional)
sudo insmod victus_battery_limiter.ko

# Check if it's working
dmesg | grep victus

# Install via DKMS
sudo mkdir -p /usr/src/victus-battery-limiter-0.1.0
sudo cp victus_battery_limiter.c Makefile dkms.conf /usr/src/victus-battery-limiter-0.1.0/
sudo sed -i 's/@_PKGBASE@/victus-battery-limiter/; s/@PKGVER@/0.1.0/' /usr/src/victus-battery-limiter-0.1.0/dkms.conf
sudo dkms add -m victus-battery-limiter -v 0.1.0
sudo dkms build -m victus-battery-limiter -v 0.1.0
sudo dkms install -m victus-battery-limiter -v 0.1.0

# Install and enable systemd service
sudo cp victus-battery-limiter.service /usr/lib/systemd/system/
sudo systemctl enable --now victus-battery-limiter.service
```

## Usage

### Check Status

```bash
# Check if module is loaded
lsmod | grep victus

# View driver logs
dmesg | grep victus

# Check current battery status
cat /sys/class/power_supply/BAT0/capacity
cat /sys/class/power_supply/BAT0/status
```

### Expected Output

When charging stops at 85%:
```
[  123.456] victus_battery_limiter: Battery at 85%, stopping charge
[  123.457] victus_battery_limiter: Charge mode set to inhibit
```

When charging resumes at 80%:
```
[  456.789] victus_battery_limiter: Battery at 80%, resuming charge
[  456.790] victus_battery_limiter: Charge mode set to auto
```

### Customize Thresholds

**The driver uses default thresholds: 85% stop, 80% resume, with a 10-second poll interval.**

If you want to change these, create `/etc/modprobe.d/victus-battery-limiter.conf`:

```bash
sudo nano /etc/modprobe.d/victus-battery-limiter.conf
```

Add the following content (adjust values as needed):

```bash
# Stop charging when battery reaches this percentage (1-100)
options victus_battery_limiter charge_stop_threshold=90

# Resume charging when battery drops to this percentage (1-100)
options victus_battery_limiter charge_start_threshold=85

# How often to check battery level (seconds, 1-300)
options victus_battery_limiter poll_interval_sec=10
```

After editing, reload the module:
```bash
sudo systemctl restart victus-battery-limiter.service
```

Or manually:
```bash
sudo rmmod victus_battery_limiter
sudo modprobe victus_battery_limiter
```

## Uninstallation

```bash
# Stop and disable the service
sudo systemctl stop victus-battery-limiter.service
sudo systemctl disable victus-battery-limiter.service

# Remove the module
sudo rmmod victus_battery_limiter

# Remove DKMS module
sudo dkms remove victus-battery-limiter/0.1.0 --all

# Remove configuration (Arch)
sudo pacman -R victus-battery-limiter-dkms

# Or manually
sudo rm /etc/modprobe.d/victus-battery-limiter.conf
sudo rm /usr/lib/systemd/system/victus-battery-limiter.service
sudo rm -rf /usr/src/victus-battery-limiter-0.1.0
```

## Technical Details

### ACPI Interface

**Write (Set Mode):**
```
\_SB.WMID.SBCO(0x0, mode, 0x0, 0x0)
  mode = 0x0: Auto (normal charging)
  mode = 0x5: Inhibit (stop charging)
```

**Read (Get Status):**
```
\_SB.WMID.GBCO()
  Returns: [status, size, {value, 0xff, 0x00, 0x00}]
  value = 0: Auto
  value = 1: Charging
  value = 4: Inhibit
```

## Troubleshooting

### Module won't load

```bash
# Check if ACPI method exists
sudo grep -r "WMID" /sys/firmware/acpi/tables/DSDT
```

If not found, your laptop may not support this interface.

### Driver not limiting charge

```bash
# Check if on AC power
cat /sys/class/power_supply/ADP1/online  # Should be "1"

# Check battery capacity
cat /sys/class/power_supply/BAT0/capacity

# Check driver state
dmesg | tail -50 | grep victus
```

### Charging LED doesn't turn white

The white LED indicates inhibit mode is active. If you see "Charge mode set to inhibit" in dmesg but no white LED, your firmware may handle LED differently.

## Development

### Project Structure

```
driver/
├── victus_battery_limiter.c       # Main driver source
├── Makefile                   # Build configuration
├── dkms.conf                  # DKMS configuration
├── victus-battery-limiter.service  # systemd unit that loads the module
├── LICENSE                    # GPL-2.0
└── README.md                  # This file
```

### Contributing

Contributions are not expected; this is a personal project for a specific laptop.
You are welcome to fork the repository and modify or maintain your own copy for
your needs. There is no expectation that you submit changes upstream or that
the original project will provide support. Forks and redistributed versions
remain subject to the GPL-2.0 license.

## Sleep and Poweroff Behavior

The driver can optionally write **HOLD mode** (firmware command `0x3`) before the machine enters sleep or powers off. HOLD is meant to block or slow charging while the laptop is off. On this laptop (HP Victus 15-fa1xxx, board 8BB1, BIOS F.23), HOLD only slows charging to about 2–3 W instead of stopping it entirely, and the EC clears it on every AC replug.

**What this means in practice:**
- If the charger stays plugged in and you never unplug it during sleep or while powered off, HOLD keeps the charge level nearly flat.
- If the charger is unplugged and replugged while the machine is asleep or off, the firmware resets to normal charging. HOLD slows this to about 2 W, so a long overnight sleep still ends near 100%.
- The driver re-asserts the 85% limit on wake or next boot.

This feature is disabled by default because it does not provide a reliable off-state charge limit on this hardware. You can enable it with a kernel module parameter:

```bash
options victus_battery_limiter hold_when_off=1
```

The driver makes no changes at poweroff if the battery is at or below the resume threshold (default 80%), so a low battery can still charge while the machine is off.

## License

GPL-2.0 — same as the Linux kernel. You are free to use, modify, and distribute this under the GPL-2.0 terms.

## Credits

- Learned the ACPI interface from [hp-charge-limit-rs](https://github.com/kralonur/hp-charge-limit-rs) by kralonur
- Built with AI

---

**Warning:** This driver directly manipulates battery charging firmware. Use it at your own risk, and monitor battery behavior after installation.

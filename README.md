# HP Victus Battery Charge Limiter

Linux kernel driver for HP Victus laptops to limit battery charging using HP WMI (`0x2B`).

## Installation

### Option 1: Arch/PKGBUILD (Recommended)
Use this if you are on Arch Linux or an Arch-based distribution. This handles all dependencies, installation, and removal automatically.

```bash
# 1. Navigate to the packaging directory
cd packaging

# 2. Build and install
makepkg -si

# 3. Load the module
sudo modprobe victus_battery_limiter
```

### Option 2: Manual DKMS Build
If not using Arch, install the DKMS package for your distribution and follow these steps:

```bash
# 1. Dependencies (example for Debian/Ubuntu)
sudo apt install dkms build-essential linux-headers-$(uname -r)

# 2. Add and build
sudo cp -r driver /usr/src/victus-battery-limiter-0.1.2
sudo dkms add -m victus-battery-limiter -v 0.1.2
sudo dkms build -m victus-battery-limiter -v 0.1.2
sudo dkms install -m victus-battery-limiter -v 0.1.2

# 3. Setup autoload
sudo cp driver/victus-battery-limiter-modules-load.conf /etc/modules-load.d/victus-battery-limiter.conf
sudo cp driver/victus-battery-limiter-modprobe.conf /etc/modprobe.d/victus-battery-limiter.conf

# 4. Load
sudo modprobe victus_battery_limiter
```

## Configuration
The package ships defaults in `/usr/lib/modprobe.d/victus-battery-limiter.conf`.
To override them, create `/etc/modprobe.d/victus-battery-limiter.conf` (or edit the file in `/usr/lib/modprobe.d/` for manual installs):
- `charge_stop_threshold` (default: 80)
- `charge_start_threshold` (default: 75)
- `poll_interval_sec` (default: 30)

Reload: `sudo rmmod victus_battery_limiter && sudo modprobe victus_battery_limiter`

## Uninstallation

### Via Pacman (if installed via PKGBUILD)
```bash
sudo pacman -Rns victus-battery-limiter-dkms
```

### Manual
```bash
sudo rmmod victus_battery_limiter
sudo dkms remove victus-battery-limiter/0.1.2 --all
sudo rm -f /etc/modprobe.d/victus-battery-limiter.conf /etc/modules-load.d/victus-battery-limiter.conf
sudo rm -rf /usr/src/victus-battery-limiter-0.1.2
```

## License
GPL-2.0

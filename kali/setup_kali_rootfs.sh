#!/bin/bash
set -euxo pipefail
export DEBIAN_FRONTEND=noninteractive

echo "thyme-kali" > /etc/hostname
cat << 'HOSTS' > /etc/hosts
127.0.0.1 localhost
127.0.1.1 thyme-kali
HOSTS

sed -i 's/^# *en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' /etc/locale.gen
locale-gen
update-locale LANG=en_US.UTF-8
ln -sf /usr/share/zoneinfo/Asia/Ho_Chi_Minh /etc/localtime

cat << 'SOURCES' > /etc/apt/sources.list
deb http://http.kali.org/kali kali-rolling main contrib non-free non-free-firmware
SOURCES

apt-get update

# Preseed wireshark non-root capture
echo "wireshark-common wireshark-common/install-setuid boolean true" | debconf-set-selections

# Core system, networking, Bluetooth, storage, SSH, firmware
apt-get install -y --no-install-recommends \
  openssh-server network-manager wpasupplicant bluez rfkill \
  usbutils pciutils iw wireless-tools parted gdisk e2fsprogs cloud-guest-utils \
  git nano vim tmux htop bash-completion less file psmisc dbus-user-session \
  firmware-qcom-soc firmware-atheros

# Mobile Wayland desktop: Phosh + Phoc + OSK + Mesa Freedreno Adreno 650 + PipeWire
apt-get install -y \
  phosh phosh-plugins phoc \
  gnome-console gnome-control-center nautilus firefox-esr \
  mesa-vulkan-drivers libgl1-mesa-dri libegl-mesa0 libegl1 libgles2 xwayland \
  fonts-dejavu fonts-noto-color-emoji \
  pipewire pipewire-pulse wireplumber xdg-desktop-portal-gtk

# Core everyday Kali network/pentest toolkit (expandable via apt on 128 GB USB)
KALI_PKGS="nmap netcat-traditional tcpdump tshark wireshark aircrack-ng hydra sqlmap gobuster nikto john python3 python3-pip python3-scapy whois dnsutils macchanger socat proxychains4 openvpn wireguard-tools"
if ! apt-get install -y --no-install-recommends $KALI_PKGS; then
  for p in $KALI_PKGS; do
    apt-get install -y --no-install-recommends "$p" || echo "WARN: skipped $p"
  done
fi

# Create user kali / kali (UID 1000) with hardware & sudo groups
if ! id -u kali >/dev/null 2>&1; then
  useradd -m -u 1000 -s /bin/bash -G sudo,video,render,netdev,bluetooth,plugdev,audio,input,wireshark kali
fi
echo "kali:kali" | chpasswd
echo "root:kali" | chpasswd

# Enable SSH password login for easy remote access
mkdir -p /etc/ssh/sshd_config.d
cat << 'SSH' > /etc/ssh/sshd_config.d/99-thyme.conf
PermitRootLogin yes
PasswordAuthentication yes
SSH

# Phoc output scaling for 6.67" 1080x2340 OLED (scale 2.5 => 432x936 logical)
mkdir -p /etc/phosh
cat << 'PHOC' > /etc/phosh/phoc.ini
[output:DSI-1]
scale = 2.5
mode = 1080x2340@60
PHOC

# Safe OLED brightness cap on boot (~17% = 350/2047)
cat << 'BLSH' > /usr/local/sbin/thyme-safe-brightness.sh
#!/bin/sh
for bl in /sys/class/backlight/*; do
  [ -w "$bl/brightness" ] || continue
  echo 350 > "$bl/brightness" 2>/dev/null || true
done
exit 0
BLSH
chmod 0755 /usr/local/sbin/thyme-safe-brightness.sh

cat << 'BLSVC' > /etc/systemd/system/thyme-safe-brightness.service
[Unit]
Description=Set safe initial OLED brightness on Xiaomi Mi 10S
Before=phosh.service
After=systemd-udev-settle.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/thyme-safe-brightness.sh

[Install]
WantedBy=multi-user.target
BLSVC

# Auto-expand USB GPT + ext4 rootfs to full 128 GB on first boot
cat << 'GROWSH' > /usr/local/sbin/thyme-growpart.sh
#!/bin/sh
set -e
ROOT_SRC=$(findmnt -n -o SOURCE /)
case "$ROOT_SRC" in
  /dev/sd[a-z][0-9]*|/dev/nvme*p[0-9]*)
    DISK=$(lsblk -no PKNAME "$ROOT_SRC" | head -n1)
    PART=$(cat "/sys/class/block/$(basename "$ROOT_SRC")/partition")
    if [ -n "$DISK" ] && [ -n "$PART" ]; then
      sgdisk -e "/dev/$DISK" 2>/dev/null || true
      growpart "/dev/$DISK" "$PART" || true
      resize2fs "$ROOT_SRC" || true
    fi
    ;;
esac
touch /var/lib/thyme-resized
GROWSH
chmod 0755 /usr/local/sbin/thyme-growpart.sh

cat << 'GROWSVC' > /etc/systemd/system/thyme-growpart.service
[Unit]
Description=Expand Kali USB rootfs to full disk on first boot
ConditionPathExists=!/var/lib/thyme-resized
After=local-fs.target

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/thyme-growpart.sh

[Install]
WantedBy=multi-user.target
GROWSVC

# Ensure Phosh boots cleanly as user kali (UID 1000) without broken greeter stalls
mkdir -p /etc/systemd/system/phosh.service.d
cat << 'PHOSHDROP' > /etc/systemd/system/phosh.service.d/10-kali-user.conf
[Service]
User=1000
PAMName=login
PHOSHDROP

# fstab by LABEL (zero broken device-specific /boot mounts)
cat << 'FSTAB' > /etc/fstab
LABEL=kali-rootfs  /  ext4  defaults,noatime,errors=remount-ro  0  1
FSTAB

# Clear Boot Menu entry name
sed -i 's/^PRETTY_NAME=.*/PRETTY_NAME="Kali Linux ARM64 Phosh (Mi 10S)"/' /etc/os-release || true

systemctl enable NetworkManager bluetooth ssh phosh thyme-safe-brightness thyme-growpart || true
systemctl mask systemd-backlight@.service || true

ls -la /usr/lib/systemd/system/phosh.service /lib/systemd/system/phosh.service 2>/dev/null || true

apt-get clean

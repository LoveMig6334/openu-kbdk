#!/bin/sh
# wifi — join/status/off for the KidBright µAI (RTL8189FS).
# Wraps the board's stock wpa_supplicant + udhcpc; 2.4 GHz b/g/n only.
# Deployed to /usr/bin/wifi by `make deploy-wifi`.

# Config lives on tmpfs: the rootfs ext4 is aborted-read-only (recorded fs
# errors; rw remount refused) — credentials are re-supplied per `wifi join`.
# The script itself installs to /mnt/UDISK/kbdk (vfat, rw, persistent).
CONF=/tmp/wpa_supplicant.conf
IFACE=wlan0
DHCP_SCRIPT=/mnt/UDISK/kbdk/wifi-dhcp.script

die() { echo "wifi: $*" >&2; exit 1; }

get_ip() { ifconfig $IFACE 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p'; }

case "$1" in
join)
    SSID=$2
    PSK=$3
    [ -n "$SSID" ] || die 'usage: wifi join "SSID" "PSK"   (empty PSK = open network)'
    ifconfig $IFACE up 2>/dev/null
    killall wpa_supplicant 2>/dev/null
    killall udhcpc 2>/dev/null
    sleep 1
    {
        echo "ctrl_interface=/var/run/wpa_supplicant"
        echo "update_config=1"
        echo "country=TH"
        echo ""
        echo "network={"
        echo "    ssid=\"$SSID\""
        if [ -n "$PSK" ]; then
            echo "    psk=\"$PSK\""
            echo "    key_mgmt=WPA-PSK"
        else
            echo "    key_mgmt=NONE"
        fi
        echo "}"
    } > $CONF
    wpa_supplicant -B -i $IFACE -c $CONF >/dev/null 2>&1 \
        || die "wpa_supplicant failed to start"
    n=0
    state=
    while [ $n -lt 20 ]; do
        state=$(wpa_cli -i $IFACE status 2>/dev/null | sed -n 's/^wpa_state=//p')
        [ "$state" = "COMPLETED" ] && break
        n=$((n+1))
        sleep 1
    done
    if [ "$state" != "COMPLETED" ]; then
        wpa_cli -i $IFACE status >&2
        die "association timeout (state=${state:-unknown})"
    fi
    udhcpc -i $IFACE -s $DHCP_SCRIPT -n -q -t 8 -T 2 >/dev/null 2>&1
    n=0
    IP=
    while [ $n -lt 10 ]; do
        IP=$(get_ip)
        [ -n "$IP" ] && break
        n=$((n+1))
        sleep 1
    done
    [ -n "$IP" ] || die "associated but no DHCP lease"
    echo "IP $IP"
    ;;
status)
    if ! wpa_cli -i $IFACE status 2>/dev/null; then
        echo "wpa_supplicant not running"
    fi
    wpa_cli -i $IFACE signal_poll 2>/dev/null | sed -n 's/^RSSI=/rssi=/p'
    IP=$(get_ip)
    echo "ip=${IP:-none}"
    ;;
off)
    killall wpa_supplicant 2>/dev/null
    killall udhcpc 2>/dev/null
    ifconfig $IFACE 0.0.0.0 2>/dev/null
    echo "wifi off"
    ;;
*)
    echo 'usage: wifi join "SSID" "PSK" | wifi status | wifi off' >&2
    exit 1
    ;;
esac

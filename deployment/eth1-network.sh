#!/bin/sh
set -eu
export LC_ALL=C

device=eth1
manual=2k1000-eth1-manual
dhcp=2k1000-eth1-dhcp

nm() { /usr/bin/nmcli "$@"; }

value() {
    [ -n "$2" ] && [ "$2" != -- ] || return 0
    nm -t -e no -f "$1" connection show uuid "$2" | cut -d: -f2-
}

active_uuid() {
    nm -t -e no -f GENERAL.CON-UUID device show "$device" | cut -d: -f2-
}

profile_uuid() {
    nm -t -e no -f UUID,NAME connection show | awk -F: -v name="$1" '$2 == name { print $1 }'
}

show_status() {
    active=$(active_uuid)
    mode=unknown
    case "$(value ipv4.method "$active" 2>/dev/null)" in
        manual) mode=manual ;;
        auto) mode=dhcp ;;
    esac
    saved=$(profile_uuid "$manual")
    if [ "$mode" = unknown ]; then
        if [ "$(value connection.autoconnect "$(profile_uuid "$dhcp")" 2>/dev/null)" = yes ]; then
            mode=dhcp
        elif [ "$(value connection.autoconnect "$saved" 2>/dev/null)" = yes ]; then
            mode=manual
        fi
    fi
    if [ -z "$saved" ] && [ "$mode" = manual ]; then saved=$active; fi
    if [ -z "$saved" ]; then saved=$(profile_uuid "$device"); fi
    address=$(value ipv4.addresses "$saved" 2>/dev/null | cut -d, -f1)
    printf '%s %s\n' "$mode" "${address:--}"
}

restore_active() {
    nm --wait 4 connection down uuid "$uuid" >/dev/null 2>&1 || true
    if [ -n "$previous" ] && [ "$previous" != -- ]; then
        if nm --wait 8 connection up uuid "$previous" ifname "$device" >/dev/null 2>&1; then
            return 0
        fi
        [ -n "$backup" ] || return 1
        nm --wait 8 connection up uuid "$backup" ifname "$device" >/dev/null 2>&1 || return 1
        backup=
    fi
}

create_profile() {
    profile_name=$1
    shift
    nm connection add type ethernet ifname "$device" con-name "$profile_name" \
        connection.autoconnect no connection.autoconnect-priority 100 ipv6.method ignore ipv4.may-fail no \
        "$@" >/dev/null
}

check_management_overlap() {
    /sbin/ip -o -4 addr show dev "$device" | awk '{print $4}' |
        awk -v management="$(/sbin/ip -o -4 addr show dev eth0 | awk '{print $4}')" '
        function ip(s, bytes) { split(s,bytes,"."); return ((bytes[1]*256+bytes[2])*256+bytes[3])*256+bytes[4] }
        {
            n=split(management,addresses); split($1,test,"/")
            for (i=1;i<=n;i++) {
                split(addresses[i],mgr,"/")
                p=test[2] < mgr[2] ? test[2] : mgr[2]
                scale=2^(32-p)
                if (int(ip(test[1])/scale)==int(ip(mgr[1])/scale)) overlap=1
            }
        }
        END { exit overlap ? 1 : 0 }'
}

case "${1:-}" in
    status) show_status; exit ;;
    manual) name=$manual; other=$dhcp; method=manual ;;
    dhcp) name=$dhcp; other=$manual; method=auto ;;
    *) exit 2 ;;
esac

previous=$(active_uuid)
uuid=$(profile_uuid "$name")
other_uuid=$(profile_uuid "$other")
previous_address=
previous_auto=no
backup=

cleanup_backup() {
    if [ -n "$backup" ]; then
        nm connection delete uuid "$backup" >/dev/null 2>&1 || true
    fi
}
trap cleanup_backup EXIT

# An externally created, unsaved profile can disappear on deactivation.
if [ -n "$previous" ] && [ "$previous" != -- ] && [ "$previous" != "$uuid" ] &&
   [ "$previous" != "$other_uuid" ]; then
    backup_name=2k1000-eth1-rollback-$$
    nm connection clone --temporary uuid "$previous" "$backup_name" >/dev/null
    backup=$(profile_uuid "$backup_name")
    [ -n "$backup" ]
    if [ "$(value connection.autoconnect "$backup")" = yes ]; then
        nm connection modify uuid "$backup" connection.autoconnect no >/dev/null
    fi
    if [ "$method" = auto ] && [ -z "$other_uuid" ] && [ "$(value ipv4.method "$previous")" = manual ]; then
        saved_address=$(value ipv4.addresses "$previous" | cut -d, -f1)
        if [ -n "$saved_address" ] && [ "$saved_address" != -- ]; then
            create_profile "$manual" ipv4.method manual ipv4.addresses "$saved_address" ipv4.never-default yes
            other_uuid=$(profile_uuid "$manual")
        fi
    fi
fi

if [ -z "$uuid" ]; then
    if [ "$method" = manual ]; then
        create_profile "$name" ipv4.method manual ipv4.addresses "$2" ipv4.never-default yes
    else
        create_profile "$name" ipv4.method auto ipv4.route-metric 600
    fi
    uuid=$(profile_uuid "$name")
else
    [ "$(value connection.interface-name "$uuid")" = "$device" ]
    previous_auto=$(value connection.autoconnect "$uuid")
    if [ "$method" = manual ]; then
        previous_address=$(value ipv4.addresses "$uuid")
        nm connection modify uuid "$uuid" ipv4.method manual ipv4.addresses "$2" ipv4.gateway '' ipv4.never-default yes >/dev/null
    fi
fi

rollback() {
    if [ -n "$previous_address" ]; then
        nm connection modify uuid "$uuid" ipv4.addresses "$previous_address" >/dev/null || return 1
    fi
    nm connection modify uuid "$uuid" connection.autoconnect "$previous_auto" >/dev/null || return 1
    restore_active
}

if ! nm --wait 14 connection up uuid "$uuid" ifname "$device" >/dev/null 2>&1 ||
   [ -z "$(/sbin/ip -o -4 addr show dev "$device")" ]; then
    rollback || exit 5
    [ "$method" = auto ] && exit 3
    exit 1
fi
if [ "$method" = auto ] && ! check_management_overlap; then
    rollback || exit 5
    exit 4
fi

if ! nm connection modify uuid "$uuid" connection.autoconnect yes >/dev/null; then
    rollback || exit 5
    exit 1
fi
if [ -n "$other_uuid" ] && [ "$(value connection.interface-name "$other_uuid")" = "$device" ]; then
    if ! nm connection modify uuid "$other_uuid" connection.autoconnect no >/dev/null; then
        rollback || exit 5
        exit 1
    fi
fi
show_status

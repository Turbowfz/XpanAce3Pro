#!/system/bin/sh
# Xpan uninstall: runtime.sh performs journal-proven mount teardown; this helper
# restores the OPCameraPro completion files it replaced (backup only), clears the
# camera app data through the package manager (so no X-Pan shell is left behind)
# and uninstalls the com.xpanport.hook APK for the owning instance (no -k, so the
# Hook's app data goes too). Photos, the LSPosed DB and camera-private files in
# /data/data are never touched directly; the reset goes through "pm clear".
#
# Installer contract (installer NOT implemented here):
#  * Serialize with mkdir /data/adb/xpan-lifecycle/lock (never steal a live lock).
#  * BEFORE pm install, atomically publish a fresh UUID in current.token, cancel
#    service.d/xpan_cleanup.sh, and set MODPATH/.xpan-instance to the same UUID.
#    Keep the lock through installation; an old worker checks it before EVERY PM
#    mutation. Also rotate the token for an APK-only reinstall/update.
#  * After installation, write MODPATH/.xpan-apk-identity: the SHA256 of the
#    normalized dumpsys lines below (legacy three lines, per-user v2 four).
#    This is required for safe early-boot deferral when PM cannot supply identity.
#  * A staged modules_update/XpanAce3Pro instance also cancels old cleanup, even
#    without tokens. Disabled != removed: only a remove marker permits deferral
#    while the original module directory still exists.
# Legacy installations get a token on uninstall. If both PM and the install-time
# identity are unavailable, retain the job for manual retry, NOT a blind uninstall.

PKG=com.xpanport.hook
CAM=com.oplus.camera
BASE=/data/adb
LOG=/data/local/tmp/xpan_uninstall.log
READY_TRIES=120
UNINSTALL_TRIES=20
READY_DELAY=5
RETRY_DELAY=8
COMMAND_SECONDS=15
LOCK_TRIES=120
LOCK_DELAY=1

# The only path override is an explicit LOCAL test fixture. Never use on Android.
# No runtime-controlled pm/adb paths or arbitrary root overrides are supported.
if [ "${XPAN_TEST_MODE:-}" = 1 ]; then
    [ ! -e /system/bin/pm ] || exit 1
    case "${XPAN_TEST_ROOT:-}" in
        /tmp/xpan-uninstall-test.*|/var/tmp/xpan-uninstall-test.*) ;;
        */_tmp/xpan-runtime-test.*/*)
            case "${XPAN_TEST_ROOT##*/}" in ''|*[!0-9]*) exit 1 ;; esac
            [ -f "${XPAN_TEST_ROOT%/*}/.xpan-runtime-fixture" ] &&
                [ ! -L "${XPAN_TEST_ROOT%/*}/.xpan-runtime-fixture" ] || exit 1
            ;;
        *) exit 1 ;;
    esac
    case "$XPAN_TEST_ROOT" in *..*|*\'*|*'
'*) exit 1 ;; esac
    [ -f "$XPAN_TEST_ROOT/.xpan-uninstall-fixture" ] || exit 1
    BASE=$XPAN_TEST_ROOT/data/adb
    LOG=$XPAN_TEST_ROOT/uninstall.log
    PATH=$XPAN_TEST_ROOT/bin:/usr/bin:/bin
    READY_TRIES=3
    UNINSTALL_TRIES=3
    READY_DELAY=0
    RETRY_DELAY=0
    COMMAND_SECONDS=1
    LOCK_TRIES=3
    LOCK_DELAY=0
else
    [ -z "${XPAN_TEST_ROOT:-}" ] || exit 1
    PATH=/system/bin:/system/xbin:/data/adb/magisk:/data/adb/ksu/bin
fi
export PATH
umask 077
STATE=$BASE/xpan-lifecycle
LOCK=$STATE/lock
JOB=$BASE/service.d/xpan_cleanup.sh
GUARD_JOB=$BASE/service.d/xpan_guard.sh
ACTIVE=$BASE/modules/XpanAce3Pro
STAGED=$BASE/modules_update/XpanAce3Pro
OC=$BASE/modules/OPCameraPro
OC_BACK=$BASE/xpan-runtime/op-compat-backup
PROGRESS=$STATE/uninstall.progress
log() { printf '%s\n' "xpan cleanup: $*" >> "$LOG"; }
read_file() { [ -f "$1" ] && IFS= read -r VALUE < "$1"; }
valid_token() {
    case "$1" in ''|*[!a-zA-Z0-9_-]*) return 1 ;; esac
    [ "${#1}" -le 80 ]
}
valid_identity() {
    case "$1" in *[!0-9a-f]*|'') return 1 ;; esac
    [ "${#1}" -eq 64 ]
}
pm_run() { timeout -s KILL "$COMMAND_SECONDS" pm "$@"; }
unlock() {
    if [ "${HAVE_LOCK:-0}" = 1 ]; then
        rmdir "$LOCK" 2>/dev/null
        HAVE_LOCK=0
    fi
}
lock() {
    mkdir "$LOCK" 2>/dev/null || return 1
    HAVE_LOCK=1
}
trap 'unlock' EXIT
trap 'unlock; exit 1' HUP INT TERM

# A successful framework query AND a successful parsed user enumeration are
# required. A failing/empty pm path of the target is never evidence of absence.
package_users() {
    FRAMEWORK=$(pm_run path android 2>/dev/null) || return 1
    case "$FRAMEWORK" in package:/*) ;; *) return 1 ;; esac
    USER_OUT=$(pm_run list users 2>/dev/null) || return 1
    USERS=$(printf '%s\n' "$USER_OUT" | awk '
        /^Users:$/ { header=1; next }
        /UserInfo\{/ {
            s=$0; sub(/^.*UserInfo\{/, "", s); sub(/:.*$/, "", s)
            if (s !~ /^[0-9]+$/) bad=1; else print s
            next
        }
        /[^[:space:]]/ { bad=1 }
        END { if (!header || bad) exit 1 }
    ') || return 1
    [ -n "$USERS" ]
}
package_present() {
    PRESENT=0
    for USER in $USERS; do
        LIST=$(pm_run list packages --user "$USER" "$PKG" 2>/dev/null) || return 1
        case "$LIST" in
            "package:$PKG") PRESENT=1 ;;
            '') ;;
            *) return 1 ;;
        esac
    done
}
# Same normalization as lifecycle.sh and runtime.sh: legacy global timestamps
# retain three hash lines (supplied user times must agree). Per-user v2 uses
# owner 0 even if installed=false, otherwise the numeric lowest user with a time.
# User flags are not APK-instance identity; package_present separately proves
# installation. A present owner with no time is unknown, not a fallback to others.
package_identity() {
    IDENTITY=; ID_LINES=
    DUMP=$(timeout -s KILL "$COMMAND_SECONDS" dumpsys package "$PKG" 2>/dev/null) || return 1
    [ "${#DUMP}" -le 1048576 ] || return 1
    ID_LINES=$(printf '%s\n' "$DUMP" | LC_ALL=C awk '
        function reject() { bad=1; exit 1 }
        BEGIN { global_indent=-1; user=-1 }
        {
            bytes+=length($0)+1
            if (NR>8192 || length($0)>4096 || bytes>1048576) reject()
            s=$0; sub(/^[[:space:]]*/, "", s); indent=length($0)-length(s)
            if (s ~ /^Package([[:space:]\[]|$)/) {
                if (++packages!=1 || $0 ~ /\t/ ||
                    s !~ /^Package \[com\.xpanport\.hook\]( \([^[:space:]()]+\))?:?$/) reject()
                active=1; package_indent=indent; user=-1; next
            }
            if (active && s!="" && indent<=package_indent) {
                if (s ~ /^User/) reject()
                active=0; user=-1
            }
            if (!active) {
                if (s ~ /^(codePath|firstInstallTime|lastUpdateTime)/) reject()
                next
            }
            if (global_indent<0 && s!="") global_indent=indent
            if (s ~ /^User/) {
                if ($0 ~ /[[:cntrl:]]/ || global_indent<0 || indent!=global_indent ||
                    s !~ /^User (0|[1-9][0-9]*):([ ]+[^[:space:]].*)?$/) reject()
                id=s; sub(/^User /, "", id); sub(/:.*/, "", id)
                if (length(id)>10 || id+0>2147483647 || user_seen[id]++ || ++users>64) reject()
                user=id; user_indent=indent; child_indent=-1; next
            }
            if (s!="" && user>=0) {
                if (indent<=user_indent) user=-1
                else if (child_indent<0) child_indent=indent
            }
            if (s ~ /^(codePath|firstInstallTime|lastUpdateTime)/) {
                if ($0 ~ /\t/ || s !~ /^(codePath|firstInstallTime|lastUpdateTime)=/) reject()
                key=s; sub(/=.*/, "", key); value=substr(s, length(key)+2)
                if (value=="" || value ~ /[[:cntrl:]]/ ||
                    value ~ /^[[:space:]]/ || value ~ /[[:space:]]$/) reject()
                if (key=="firstInstallTime" && user>=0) {
                    if (indent!=child_indent || time_seen[user]++) reject()
                    times[user]=value
                } else {
                    if (user>=0 || users || global_seen[key]++ ||
                        (global_indent>=0 && indent!=global_indent)) reject()
                    global_indent=indent; fields[key]=value
                }
            }
        }
        END {
            if (bad || packages!=1 || global_seen["codePath"]!=1 ||
                global_seen["lastUpdateTime"]!=1) exit 1
            path=fields["codePath"]
            if (path !~ /^\/data\/app\/[^[:space:]]+$/ ||
                path ~ /\/\// || path ~ /\.\./ || path ~ /\\/) exit 1
            if (global_seen["firstInstallTime"]==1) {
                first=fields["firstInstallTime"]
                for (id in times) if (times[id]!=first) exit 1
            } else {
                if (user_seen["0"]) {
                    if (time_seen["0"]!=1) exit 1
                    selected="0"
                } else {
                    selected=-1
                    for (id in times) if (selected<0 || id+0<selected+0) selected=id
                    if (selected<0) exit 1
                }
                first=times[selected]
            }
            print "codePath=" path
            print "firstInstallTime=" first
            print "lastUpdateTime=" fields["lastUpdateTime"]
            if (global_seen["firstInstallTime"]!=1)
                print "identity_version=2;firstInstallTimeUser=" selected
        }
    ') || return 1
    IDENTITY=$(printf '%s\n' "$ID_LINES" | sha256sum) || return 1
    IDENTITY=${IDENTITY%% *}
    valid_identity "$IDENTITY"
}

# Called under the shared lock; token change, active replacement, staging or
# disable cancel this job. No token/versionCode alone can identify a new APK;
# compare codePath + firstInstallTime + lastUpdateTime as well.
still_owned() {
    VALUE=
    read_file "$STATE/current.token" || return 1
    [ "$VALUE" = "$TOKEN" ] || return 1
    [ ! -e "$STAGED" ] || return 1
    if [ -e "$ACTIVE" ]; then
        VALUE=
        read_file "$ACTIVE/.xpan-instance" || return 1
        [ "$VALUE" = "$TOKEN" ] || return 1
        [ ! -e "$ACTIVE/disable" ] || [ -e "$ACTIVE/remove" ] || return 1
        if [ "$DEFERRED" = 1 ]; then
            [ -e "$ACTIVE/remove" ] || return 1
        fi
    fi
}
# KSU 可能不执行 uninstall.sh：service.d 守护只在本模块目录真正缺席时清理。
# active 的 disable/remove 标记和 staged 更新都不算缺席。
absent() {
    [ ! -e "$ACTIVE" ] && [ ! -L "$ACTIVE" ] &&
        [ ! -e "$STAGED" ] && [ ! -L "$STAGED" ]
}
# 守护模式没有 active 目录可读；只认安装时固定的 token。
guard_owned() {
    VALUE=
    read_file "$STATE/current.token" || return 1
    [ "$VALUE" = "$TOKEN" ] || return 1
    absent
}
progress_owned() {
    VALUE=
    read_file "$PROGRESS" || return 1
    [ "$VALUE" = "token=$TOKEN" ]
}
stage_done() {
    progress_owned && grep -qx "done=$1" "$PROGRESS"
}
mark_stage() {
    if progress_owned; then printf 'done=%s\n' "$1" >> "$PROGRESS"; else
        { printf 'token=%s\n' "$TOKEN"; printf 'done=%s\n' "$1"; } > "$PROGRESS" || return 1
    fi
}
# 只按现有备份还原，绝不凭当前原厂来源猜历史写入；备份缺失的路径原样保留。
restore_op() {
    [ -d "$OC" ] && [ ! -L "$OC" ] || { log 'restore: OPCameraPro 不在，跳过'; return 0; }
    [ -d "$OC_BACK" ] || { log 'restore: 无备份目录，保留现状'; return 0; }
    FAIL=0
    for NAME in com.oplus.camera.unit.sdk.jar com.oplus.camera.unit.sdk.adapter.jar; do
        SRC=$OC_BACK/$NAME
        DST=$OC/system/product/framework/$NAME
        [ -f "$SRC" ] || continue
        [ -f "$DST" ] || { log "restore: 目标缺失 $NAME"; continue; }
        cmp -s "$SRC" "$DST" && continue
        TMP=$DST.xpan-restore.$$
        if cp -f "$SRC" "$TMP" && chmod 0644 "$TMP" && mv -f "$TMP" "$DST"; then
            log "restore: 已还原 $NAME"
        else
            rm -f "$TMP"; log "restore: 还原失败 $NAME"; FAIL=1
        fi
    done
    # 随包替换过的 odm native（如 libBasicTonePhoto.so）：有备份就换回 OP 原字节。
    for NAME in libBasicTonePhoto.so; do
        SRC=$OC_BACK/$NAME
        DST=$OC/system/odm/lib64/$NAME
        [ -f "$SRC" ] || continue
        [ -f "$DST" ] || { log "restore: 目标缺失 $NAME"; continue; }
        cmp -s "$SRC" "$DST" && continue
        TMP=$DST.xpan-restore.$$
        if cp -f "$SRC" "$TMP" && chmod 0644 "$TMP" && mv -f "$TMP" "$DST"; then
            log "restore: 已还原 $NAME"
        else
            rm -f "$TMP"; log "restore: 还原失败 $NAME"; FAIL=1
        fi
    done
    if [ -d "$OC_BACK/mirror" ] && [ ! -L "$OC_BACK/mirror" ]; then
        find "$OC_BACK/mirror" -type f > "$STATE/restore.list.$$" 2>/dev/null || : > "$STATE/restore.list.$$"
        while IFS= read -r SRC; do
            REL=${SRC#"$OC_BACK/mirror/"}
            case "$REL" in ''|*..*) continue ;; esac
            DST=$OC/system/$REL
            [ -f "$DST" ] || continue
            cmp -s "$SRC" "$DST" && continue
            TMP=$DST.xpan-restore.$$
            if cp -f "$SRC" "$TMP" && chmod 0644 "$TMP" && mv -f "$TMP" "$DST"; then
                log "restore: 已还原 mirror/$REL"
            else
                rm -f "$TMP"; log "restore: 还原失败 mirror/$REL"; FAIL=1
            fi
        done < "$STATE/restore.list.$$"
        rm -f "$STATE/restore.list.$$"
    fi
    find "$OC" -type f -name '*.xpan-c16-hidden' > "$STATE/restore.list.$$" 2>/dev/null || : > "$STATE/restore.list.$$"
    while IFS= read -r HID; do
        BASE_PATH=${HID%.xpan-c16-hidden}
        [ -e "$BASE_PATH" ] && continue
        if mv -f "$HID" "$BASE_PATH"; then log "restore: 已恢复隐藏文件 ${HID##*/}"; else log "restore: 恢复隐藏失败 ${HID##*/}"; FAIL=1; fi
    done < "$STATE/restore.list.$$"
    rm -f "$STATE/restore.list.$$"
    log "restore: 结束 fail=$FAIL（未覆盖用户后改且无备份的路径）"
    return "$FAIL"
}
# 卸载要求：相机应用数据清空；仅清当前用户中已安装的相机。
clear_camera() {
    package_users || { log 'camera: PM 未就绪'; return 1; }
    FAIL=0
    for USER in $USERS; do
        LIST=$(pm_run list packages --user "$USER" "$CAM" 2>/dev/null) || { FAIL=1; continue; }
        case "$LIST" in "package:$CAM") ;; *) continue ;; esac
        OUT=$(pm_run clear --user "$USER" "$CAM" 2>&1)
        RC=$?
        log "camera clear user=$USER rc=$RC: $OUT"
        [ "$RC" = 0 ] && case "$OUT" in *Success*) ;; *) FAIL=1 ;; esac || FAIL=1
    done
    [ "$FAIL" = 0 ]
}
# 卸载收尾：三阶段全部完成、且模块目录确实缺席后，清掉本模块在 /data/adb 下
# 的运行时残留（挂载日志、op-compat 备份、生命周期 token/进度、旧测试目录）。
# uninstall.sh 先跑、KSU 稍后才删模块目录，所以那一刻目录还在，状态保留给
# 开机守护；守护确认目录缺席后再执行本函数，避免 token 被提前删掉导致任务失效。
final_cleanup() {
    stage_done restore && stage_done camera && stage_done apk || {
        log 'final cleanup: 阶段未全部完成，保留状态'; return 1; }
    if ! absent; then
        log 'final cleanup: 模块目录仍在，保留状态给开机守护'
        return 0
    fi
    FAIL=0
    for DIR in "$BASE"/xpan-*; do
        [ -e "$DIR" ] || [ -L "$DIR" ] || continue
        [ -L "$DIR" ] && { log "final cleanup: 跳过符号链接 ${DIR##*/}"; FAIL=1; continue; }
        rm -rf "$DIR" || { log "final cleanup: 删除失败 ${DIR##*/}"; FAIL=1; }
    done
    for JOBFILE in "$JOB" "$GUARD_JOB"; do
        [ -e "$JOBFILE" ] || continue
        [ -L "$JOBFILE" ] && { log "final cleanup: 跳过符号链接 ${JOBFILE##*/}"; continue; }
        grep -Fqx "XPAN_JOB_TOKEN='$TOKEN'" "$JOBFILE" 2>/dev/null || continue
        rm -f "$JOBFILE" || { log "final cleanup: 删除失败 ${JOBFILE##*/}"; FAIL=1; }
    done
    [ "$FAIL" = 0 ] || { log 'final cleanup: 未完全清除，细节见上'; return 1; }
    log 'final cleanup: 运行时残留已清除'
    return 0
}
owns_job() {
    [ -f "$CUR_JOB" ] || return 1
    grep -Fqx "XPAN_JOB_TOKEN='$TOKEN'" "$CUR_JOB" && return 0
    # Migration: only the EXACT shipped legacy Xpan worker is ours. A name
    # or package string alone is not ownership of a service.d script.
    JOB_HASH=$(sha256sum "$CUR_JOB" 2>/dev/null) || return 1
    JOB_HASH=${JOB_HASH%% *}
    [ "$JOB_HASH" = 0261785d42aadaf66423999f8478f409202b86046df4848bb03eb45fb0dd1952 ]
}
remove_own_job() {
    # Never remove another token's replacement job (including after reinstall).
    if owns_job; then rm -f "$CUR_JOB" || return 1; fi
}

# Return 0: verified absent, 1: retry, 2: cancelled by replacement/reinstall.
attempt() {
    if [ "$GUARD" = 1 ]; then
        guard_owned || { log 'guard: 模块目录已回来或 token 已更换，保留任务'; return 2; }
    else
        still_owned || { log 'cancelled: module instance changed/active/disabled'; return 2; }
    fi
    package_users || { log 'PM unavailable (framework/users); retain retry'; return 1; }
    # 1) 还原本模块对 OPCameraPro 的改动（有备份才动）。
    if ! stage_done restore; then
        restore_op || { log 'restore 未完成；保留任务下次重试'; return 1; }
        mark_stage restore || { log 'restore 进度写入失败'; return 1; }
    fi
    if [ "$GUARD" = 1 ]; then guard_owned || return 2; else still_owned || return 2; fi
    # 2) 清空相机应用数据（用户明确要求；仅当前用户中已安装的相机）。
    if ! stage_done camera; then
        clear_camera || { log '相机数据清理未完成；保留任务下次重试'; return 1; }
        mark_stage camera || { log '相机清理进度写入失败'; return 1; }
    fi
    if [ "$GUARD" = 1 ]; then guard_owned || return 2; else still_owned || return 2; fi
    # 3) 完整卸载 Hook（不带 -k，不保留 APK 数据）。
    if stage_done apk; then
        return 0
    fi
    package_present || { log 'PM package query failed; retain retry'; return 1; }
    if [ "$PRESENT" = 0 ]; then
        log 'verified absent for every current user'
        mark_stage apk || return 1
        return 0
    fi
    package_identity || { log 'APK identity unavailable; retain retry'; return 1; }
    if [ -z "$EXPECTED" ] && [ "$DEFERRED" = 0 ]; then
        EXPECTED=$IDENTITY
    fi
    [ -n "$EXPECTED" ] || { log 'no uninstall-time APK identity; retain for manual retry'; return 1; }
    [ "$IDENTITY" = "$EXPECTED" ] || { log 'cancelled: installed APK identity changed'; return 2; }
    if [ "$GUARD" = 1 ]; then guard_owned || return 2; else still_owned || return 2; fi
    # Global uninstall covers secondary/work-profile users too. No -k: 用户要求
    # 卸载后不留 Hook 应用数据；相机照片/设置不动。
    OUT=$(pm_run uninstall "$PKG" 2>&1)
    RESULT=$?
    log "uninstall rc=$RESULT: $OUT"
    [ "$RESULT" = 0 ] && [ "$OUT" = Success ] || return 1
    package_users && package_present || { log 'post-uninstall PM verification failed'; return 1; }
    [ "$PRESENT" = 0 ] || { log 'still installed for at least one user'; return 1; }
    log 'APK removal verified for every current user'
    mark_stage apk || return 1
    return 0
}
write_job() {
    SCRIPT_SOURCE=$0
    if [ "$DEFERRED" = 0 ] && [ -e "$ACTIVE/payload/uninstall-apk.sh" ] && [ "${0%/*}" = "$ACTIVE" ]; then
        # The root wrapper sources this packaged helper to preserve $0 identity.
        # Copy the helper, not the wrapper which needs the soon-removed MODPATH.
        [ ! -L "$ACTIVE/payload" ] &&
            [ -f "$ACTIVE/payload/uninstall-apk.sh" ] &&
            [ ! -L "$ACTIVE/payload/uninstall-apk.sh" ] || return 1
        SCRIPT_SOURCE=$ACTIVE/payload/uninstall-apk.sh
    fi
    [ -f "$SCRIPT_SOURCE" ] && [ ! -L "$SCRIPT_SOURCE" ] || return 1
    if [ -e "$CUR_JOB" ] && ! owns_job; then
        # 只允许覆盖“本模块安装的守护副本”（新 token 重装后重新登记）。
        if [ -f "$CUR_JOB" ] && [ ! -L "$CUR_JOB" ] && grep -qx "XPAN_JOB_MODE='guard'" "$CUR_JOB"; then
            log 'replacing previous guard job with new instance token'
        else
            log 'retry path occupied by unowned job; refuse to overwrite'
            return 1
        fi
    fi
    JOB_MODE=${JOB_MODE:-retry}
    mkdir -p "$BASE/service.d" || return 1
    # Self-contained copy survives removal of the original module directory.
    # The temporary file is non-executable and published only under the lock.
    TEMP=$CUR_JOB.tmp
    {
        printf '#!/system/bin/sh\nXPAN_JOB_TOKEN=\047%s\047\nXPAN_JOB_IDENTITY=\047%s\047\n' "$TOKEN" "$EXPECTED"
        [ "$JOB_MODE" != guard ] || printf 'XPAN_JOB_MODE=\047guard\047\n'
        cat "$SCRIPT_SOURCE"
    } > "$TEMP" || { rm -f "$TEMP"; return 1; }
    chmod 0700 "$TEMP" && mv -f "$TEMP" "$CUR_JOB" || { rm -f "$TEMP"; return 1; }
    if [ "$JOB_MODE" = guard ]; then
        log 'guard job retained in service.d (bounded, no background worker)'
    else
        log 'retry job retained in service.d (bounded, no background worker)'
    fi
}

[ "$(id -u)" = 0 ] || exit 1
mkdir -p "$STATE" || exit 1
DEFERRED=0
GUARD=0
CUR_JOB=$JOB
TOKEN=
EXPECTED=
if [ -n "${XPAN_JOB_TOKEN:-}" ]; then
    DEFERRED=1
    TOKEN=$XPAN_JOB_TOKEN
    EXPECTED=${XPAN_JOB_IDENTITY:-}
    valid_token "$TOKEN" || exit 1
    [ -z "$EXPECTED" ] || valid_identity "$EXPECTED" || exit 1
    if [ "${XPAN_JOB_MODE:-}" = guard ]; then GUARD=1; CUR_JOB=$GUARD_JOB; fi
elif [ "${XPAN_ARM:-}" = 1 ]; then
    # 安装完成后的常驻守护：KSU 可能根本不执行 uninstall.sh，必须在每次开机
    # 自己判断“模块目录真的没了”，再做恢复/清数据/卸 Hook。
    [ "${0%/*}" = "$ACTIVE" ] || case "$0" in "$ACTIVE"/*|"$STAGED"/*) ;; *) exit 1 ;; esac
    grep -qx 'id=XpanAce3Pro' "$ACTIVE/module.prop" 2>/dev/null ||
        grep -qx 'id=XpanAce3Pro' "$STAGED/module.prop" 2>/dev/null || exit 1
    TOKEN_SRC=$ACTIVE
    case "${0%/*}" in "$STAGED"/*) TOKEN_SRC=$STAGED ;; esac
    read_file "$TOKEN_SRC/.xpan-instance" && valid_token "$VALUE" || exit 1
    TOKEN=$VALUE
    read_file "$TOKEN_SRC/.xpan-apk-identity" && valid_identity "$VALUE" || exit 1
    EXPECTED=$VALUE
    JOB_MODE=guard
    CUR_JOB=$GUARD_JOB
    if [ "${XPAN_ARM_LOCKED:-}" = 1 ]; then
        write_job || exit 1
    else
        lock || exit 1
        VALUE=
        if read_file "$STATE/current.token"; then [ "$VALUE" = "$TOKEN" ] || { unlock; exit 1; }; fi
        write_job || { unlock; exit 1; }
        unlock
    fi
    log '已登记开机卸载守护（模块目录缺席时清理）'
    exit 0
else
    # Only a real module instance may initialize legacy lifecycle state.
    [ "${0%/*}" = "$ACTIVE" ] || { log 'not the Xpan module uninstall hook'; exit 1; }
    grep -qx 'id=XpanAce3Pro' "$ACTIVE/module.prop" || exit 1
    WAITED=0
    INITIAL_TOKEN=
    if read_file "$ACTIVE/.xpan-instance"; then
        INITIAL_TOKEN=$VALUE
        valid_token "$INITIAL_TOKEN" || exit 1
    fi
    while ! lock; do
        # Never steal runtime/installer's lock or mutate PM while they own it.
        # A replacement seen while waiting cancels this old uninstall instance.
        [ ! -e "$STAGED" ] && [ ! -L "$STAGED" ] || exit 0
        if read_file "$ACTIVE/.xpan-instance"; then
            WAIT_TOKEN=$VALUE
            valid_token "$WAIT_TOKEN" || exit 1
            [ -z "$INITIAL_TOKEN" ] || [ "$WAIT_TOKEN" = "$INITIAL_TOKEN" ] || exit 0
            if read_file "$STATE/current.token"; then [ "$VALUE" = "$WAIT_TOKEN" ] || exit 0; fi
        fi
        WAITED=$((WAITED+1))
        [ "$WAITED" -lt "$LOCK_TRIES" ] || { log 'lifecycle lock wait exhausted; no APK mutation'; exit 1; }
        sleep "$LOCK_DELAY" || exit 1
    done
    VALUE=
    if read_file "$ACTIVE/.xpan-instance"; then
        TOKEN=$VALUE
        valid_token "$TOKEN" || { unlock; exit 1; }
        [ -z "$INITIAL_TOKEN" ] || [ "$TOKEN" = "$INITIAL_TOKEN" ] || { unlock; exit 0; }
    else
        TOKEN=legacy-$(date +%s)-$$
        printf '%s\n' "$TOKEN" > "$ACTIVE/.xpan-instance" || { unlock; exit 1; }
    fi
    VALUE=
    if read_file "$STATE/current.token"; then
        [ "$VALUE" = "$TOKEN" ] || { log 'cancelled: newer lifecycle token'; unlock; exit 0; }
    else
        printf '%s\n' "$TOKEN" > "$STATE/current.token" || { unlock; exit 1; }
    fi
    VALUE=
    if read_file "$ACTIVE/.xpan-apk-identity"; then
        valid_identity "$VALUE" || { log 'invalid installer APK identity'; unlock; exit 1; }
        EXPECTED=$VALUE
    fi
    attempt
    RESULT=$?
    if [ "$RESULT" = 0 ] || [ "$RESULT" = 2 ]; then
        [ "$RESULT" = 0 ] && final_cleanup
        remove_own_job
        RESULT=$?
    else
        write_job
        # Failure is not success, even when a retry artifact was written.
        RESULT=1
    fi
    unlock
    exit "$RESULT"
fi

# PM readiness waiting is bounded, and timeout is NOT logged as readiness.
# 守护模式还要等 sys.boot_completed，不能把开机中的 PM 假成功当成就绪。
I=0
READY=0
while [ "$I" -lt "$READY_TRIES" ]; do
    I=$((I+1))
    # 开机时 service/tick 会短暂持锁；忙就等下一轮，不放弃任务。
    lock || { [ "$I" -ge "$READY_TRIES" ] || sleep "$LOCK_DELAY"; continue; }
    if [ "$GUARD" = 1 ]; then
        if ! guard_owned; then
            # 守护常驻：模块还在/换了新 token 都只暂停，不删任务；重装会重新登记。
            log 'guard: 模块目录仍在或 token 已更换，本轮不清理，保留守护'
            unlock
            exit 0
        fi
    elif ! still_owned; then
        log 'cancelled before waiting: replacement/active/disabled module'
        remove_own_job
        RESULT=$?
        unlock
        exit "$RESULT"
    fi
    if [ "$GUARD" = 1 ]; then
        [ "$(getprop sys.boot_completed 2>/dev/null)" = 1 ] || { unlock; sleep "$READY_DELAY"; continue; }
    fi
    if package_users; then READY=1; fi
    unlock
    [ "$READY" = 1 ] && break
    [ "$I" -ge "$READY_TRIES" ] || sleep "$READY_DELAY"
done
[ "$READY" = 1 ] || { log 'PM readiness timeout; job retained'; exit 1; }
log 'PM ready'
N=0
while [ "$N" -lt "$UNINSTALL_TRIES" ]; do
    N=$((N+1))
    # 锁忙只算一次重试，不当成放弃；本轮结束后统一按 RETRY_DELAY 等待。
    if ! lock; then
        log 'lifecycle lock busy; keep job'
        [ "$N" -ge "$UNINSTALL_TRIES" ] || sleep "$RETRY_DELAY"
        continue
    fi
    attempt
    RESULT=$?
    if [ "$RESULT" = 0 ] || [ "$RESULT" = 2 ]; then
        [ "$RESULT" = 0 ] && final_cleanup
        remove_own_job
        RESULT=$?
        unlock
        exit "$RESULT"
    fi
    unlock
    [ "$N" -ge "$UNINSTALL_TRIES" ] || sleep "$RETRY_DELAY"
done
log 'uninstall attempts exhausted; job retained for next boot/manual retry'
exit 1

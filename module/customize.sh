#!/system/bin/sh
# Magisk and KernelSU installer: never opt into automatic system/ mounting.
# Output is a short, plain-language progress report; detailed diagnostics stay in
# /data/local/tmp/xpan_install.log instead of scrolling past the user.
SKIPMOUNT=true
export SKIPMOUNT

STEP=0
say() {
    if command -v ui_print >/dev/null 2>&1; then ui_print "$1"; else printf '%s\n' "$1"; fi
}
step() { STEP=$((STEP + 1)); say ""; say "$STEP/5  $1"; }
xpan_abort() {
    say ""
    say "× 安装中止：$1"
    exit 1
}

say "XpanAce3Pro v2.4 安装程序"
say "一加 Ace 3 Pro 哈苏 X-Pan 模块"

step "检查模块文件"
[ -n "${MODPATH:-}" ] && [ -d "$MODPATH" ] && [ ! -L "$MODPATH" ] || xpan_abort "模块目录无效"
[ "${BOOTMODE:-}" = true ] || xpan_abort "请在已开机的系统中安装（不支持 recovery 安装）"
# Refuse old overlays rather than silently letting a root manager mount them.
for XPAN_OVERLAY in system vendor product system_ext odm; do
    [ ! -e "$MODPATH/$XPAN_OVERLAY" ] && [ ! -L "$MODPATH/$XPAN_OVERLAY" ] ||
        xpan_abort "模块内含旧式分区覆盖目录，请使用正式包"
done
[ ! -e "$MODPATH/system.prop" ] && [ ! -L "$MODPATH/system.prop" ] ||
    xpan_abort "模块内含静态属性文件，请使用正式包"
for XPAN_SCRIPT in runtime.sh post-fs-data.sh service.sh lifecycle.sh uninstall.sh parent-context.sh; do
    [ -f "$MODPATH/$XPAN_SCRIPT" ] && [ ! -L "$MODPATH/$XPAN_SCRIPT" ] ||
        xpan_abort "模块脚本缺失或异常"
done
chmod 0755 "$MODPATH/runtime.sh" "$MODPATH/post-fs-data.sh" "$MODPATH/service.sh" \
    "$MODPATH/lifecycle.sh" "$MODPATH/uninstall.sh" || xpan_abort "无法设置脚本权限"
# KernelSU 解包不会保留 ZIP 里的可执行位：补丁工具必须在这里恢复 +x，否则 runtime 会拒绝。
if [ -f "$MODPATH/payload/xpan-patch" ] && [ ! -L "$MODPATH/payload/xpan-patch" ]; then
    chmod 0755 "$MODPATH/payload/xpan-patch" || xpan_abort "无法设置补丁工具权限"
fi
say "  文件完整"

step "检查本机机型与相机版本"
MODEL=$(getprop ro.product.model 2>/dev/null) || MODEL=
[ "$MODEL" = PJX110 ] || xpan_abort "机型不是 PJX110（当前：${MODEL:-未知}）"
CAMERA_VER=$(dumpsys package com.oplus.camera 2>/dev/null |
    sed -n 's/^[[:space:]]*versionName=\([0-9][0-9.]*\).*/\1/p' | head -n 1)
case "$CAMERA_VER" in
    # 仅检测必要条件：机型 PJX110 + 相机大版本 6.x/7.x；不校验 ROM 指纹或文件哈希。
    6.*) CAMERA_GEN=C16 ;;
    7.*) CAMERA_GEN=C17 ;;
    *) xpan_abort "相机版本不受支持（当前：${CAMERA_VER:-未读到}）；仅支持 6.x / 7.x" ;;
esac
say "  机型 PJX110，相机 $CAMERA_VER（$CAMERA_GEN 路线）"

step "校验本机配置与 SDK，并安装配套 Hook APK"
say "  自动清理旧模块残留，并迁移配套 APK"
INSTALL_OUT=$MODPATH/.install-step.log
INSTALL_LOG=/data/local/tmp/xpan_install.log
[ "${XPAN_TEST_MODE:-}" != 1 ] || INSTALL_LOG=$XPAN_TEST_ROOT/install.log
: > "$INSTALL_OUT"
INSTALL_RC_FILE=$MODPATH/.install-rc.$$
# runtime 的关键进度实时转播到安装界面；全量输出仍落 INSTALL_OUT/INSTALL_LOG。
( sh "$MODPATH/runtime.sh" install "$MODPATH" 2>&1
  printf '%s\n' "$?" > "$INSTALL_RC_FILE" ) |
    while IFS= read -r INSTALL_LINE || [ -n "$INSTALL_LINE" ]; do
        printf '%s\n' "$INSTALL_LINE" >> "$INSTALL_OUT"
        case "$INSTALL_LINE" in
            *"已自动清理旧"*|*"op-compat:"*|*"install rc="*|*"已自动迁移跨签名"*|\
*"补全已更新"*|*"安装迁移完成"*|*"开始清理旧"*|*"开始安装配套"*|*"身份登记完成"*)
                say "  ${INSTALL_LINE#xpan runtime: }" ;;
        esac
    done
INSTALL_RC=$(cat "$INSTALL_RC_FILE" 2>/dev/null || printf '1')
rm -f "$INSTALL_RC_FILE"
while IFS= read -r INSTALL_LINE || [ -n "$INSTALL_LINE" ]; do
    printf '%s\n' "$INSTALL_LINE" >> "$INSTALL_LOG"
done < "$INSTALL_OUT"
if [ "$INSTALL_RC" != 0 ]; then
    INSTALL_REASON=
    while IFS= read -r INSTALL_LINE || [ -n "$INSTALL_LINE" ]; do
        case "$INSTALL_LINE" in
            'xpan install: '*) INSTALL_REASON=${INSTALL_LINE#xpan install: } ;;
            'xpan runtime: op-compat:'*|'xpan runtime: 已自动清理'*|'xpan runtime: OPCameraPro 的 C16 SDK'*|\
'xpan runtime: 开始清理旧'*|'xpan runtime: 开始安装配套'*|'xpan runtime: Hook APK 与实例身份登记完成') ;;
            'xpan runtime: '*) [ -n "$INSTALL_REASON" ] || INSTALL_REASON=${INSTALL_LINE#xpan runtime: } ;;
        esac
    done < "$INSTALL_OUT"
    rm -f "$INSTALL_OUT"
    xpan_abort "${INSTALL_REASON:-安装迁移未完成}；详细日志：$INSTALL_LOG"
fi
rm -f "$INSTALL_OUT"
if [ -s "$MODPATH/.xpan-reboot-required" ]; then
    say "  补全已更新，重启手机后生效"
else
    say "  配置与 SDK 存在，配套 APK 已安装"
fi

step "核对安装结果"
[ -s "$MODPATH/.xpan-instance" ] || xpan_abort "安装实例编号未生成"
[ -s "$MODPATH/.xpan-apk-identity" ] || xpan_abort "Hook APK 身份未登记"
say "  安装完成，实例已登记"

step "完成"
say ""
say "接下来两步："
say "  1. 打开 LSPosed，勾选 XpanAce3Pro，作用域选“相机”"
if [ -s "$MODPATH/.xpan-reboot-required" ]; then
    say "  2. 重启手机，使兼容补全与旧挂载清理生效"
else
    say "  2. 重启相机（不是重启手机）"
fi
say ""
say "提示：本模块不改动 OPCameraPro。C17 的 XPAN 配置在安装和开机时基于当前原厂配置生成，"
say "      调色盘、滤镜等原厂功能保持不变；卸载本模块会清理本模块的 Hook APK。"

package com.xpanport.hook;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.os.Build;

/** 实际相机版本与反射契约分别验证，不能以 Android 版本猜混淆名。 */
final class CameraProfile {
    enum Generation { C16, C17, UNSUPPORTED }

    final Generation generation;
    final String cameraVersion;
    final String buildFingerprint;

    private CameraProfile(Generation generation, String version, String fingerprint) {
        this.generation = generation;
        this.cameraVersion = version;
        this.buildFingerprint = fingerprint;
    }

    static CameraProfile read(Context context) throws Exception {
        if (context == null || !"com.oplus.camera".equals(context.getPackageName())) {
            throw new IllegalArgumentException("Not the camera context");
        }
        PackageInfo info = context.getPackageManager().getPackageInfo("com.oplus.camera", 0);
        String version = info.versionName == null ? "" : info.versionName;
        return select(Build.MODEL, version, Build.FINGERPRINT);
    }

    static CameraProfile select(String model, String version, String fingerprint) {
        // 大版本即代际：6.x 走 C16 路线、7.x 走 C17 路线，不再要求逐位版本号相同。
        // 各组件仍以随包已核对的精确版本串作为门禁标签；真正是否兼容由反射描述符
        // 逐项绑定决定，绑定失败即不安装（不会以版本号相同冒充兼容）。
        if ("PJX110".equals(model) && version != null) {
            if (version.matches("6\\.[0-9].*")) {
                return new CameraProfile(Generation.C16, "6.020.876", fingerprint);
            }
            if (version.matches("7\\.[0-9].*")) {
                return new CameraProfile(Generation.C17, "7.013.51", fingerprint);
            }
        }
        return new CameraProfile(Generation.UNSUPPORTED, version == null ? "" : version, fingerprint);
    }
}

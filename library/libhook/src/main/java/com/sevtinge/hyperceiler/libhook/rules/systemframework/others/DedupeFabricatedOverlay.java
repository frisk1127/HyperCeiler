/*
 * This file is part of HyperCeiler.
 *
 * HyperCeiler is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, either version 3 of the
 * License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * Copyright (C) 2023-2026 HyperCeiler Contributions
 */
package com.sevtinge.hyperceiler.libhook.rules.systemframework.others;

import com.sevtinge.hyperceiler.common.log.XposedLog;
import com.sevtinge.hyperceiler.libhook.base.BaseHook;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.ConcurrentHashMap;

import io.github.lingqiqi5211.ezhooktool.xposed.common.HookParam;
import io.github.lingqiqi5211.ezhooktool.xposed.java.IMethodHook;

/**
 * 跳过内容未变化的 FabricatedOverlay 重复注册（如重启 SystemUI 时重新下发相同莫奈取色 RRO），
 * 避免触发全系统资源刷新误杀后台冻结应用；颜色或条目实际变化时正常放行热切换。
 */
public class DedupeFabricatedOverlay extends BaseHook {

    private static final String OMS_IMPL_CLASS = "com.android.server.om.OverlayManagerServiceImpl";
    private static final String FABRICATED_CLASS = "android.os.FabricatedOverlayInternal";
    private static final String OVERLAY_ID_CLASS = "android.content.om.OverlayIdentifier";

    private static final Map<String, String> FINGERPRINTS = new ConcurrentHashMap<>();
    private static final ThreadLocal<String[]> PENDING = new ThreadLocal<>();

    @Override
    public void init() {
        Class<?> omsImpl = findClassIfExists(OMS_IMPL_CLASS);
        Class<?> fabricatedClass = findClassIfExists(FABRICATED_CLASS);
        Class<?> overlayIdClass = findClassIfExists(OVERLAY_ID_CLASS);
        if (omsImpl == null || fabricatedClass == null || overlayIdClass == null) {
            return;
        }

        findAndHookMethod(omsImpl, "registerFabricatedOverlay", fabricatedClass, new IMethodHook() {
            @Override
            public void before(HookParam param) {
                PENDING.remove();
                Object overlay = param.getArgs()[0];
                if (overlay == null) return;

                String pkg = asString(getObjectField(overlay, "packageName"));
                String name = asString(getObjectField(overlay, "overlayName"));
                String targetPkg = asString(getObjectField(overlay, "targetPackageName"));
                if (pkg == null || name == null || targetPkg == null) return;

                String fp = computeFingerprint(overlay, pkg, name, targetPkg);
                if (fp == null) return;

                String key = pkg + ":" + name;
                PENDING.set(new String[]{key, fp});

                String cached = FINGERPRINTS.get(key);
                if (fp.equals(cached) && isIntactForAllUsers(param.getThisObject(), overlayIdClass, pkg, name, targetPkg)) {
                    param.setResult(Collections.emptySet());
                    XposedLog.i(TAG, getPackageName(), "Skipped unchanged fabricated overlay: " + key);
                }
            }

            @Override
            public void after(HookParam param) {
                String[] pending = PENDING.get();
                PENDING.remove();
                if (pending != null && param.getThrowable() == null) {
                    FINGERPRINTS.put(pending[0], pending[1]);
                }
            }
        });

        findAndHookMethod(omsImpl, "unregisterFabricatedOverlay", overlayIdClass, new IMethodHook() {
            @Override
            public void after(HookParam param) {
                Object overlayId = param.getArgs()[0];
                if (overlayId == null) return;
                String pkg = asString(callMethod(overlayId, "getPackageName"));
                String name = asString(callMethod(overlayId, "getOverlayName"));
                if (pkg != null && name != null) {
                    FINGERPRINTS.remove(pkg + ":" + name);
                }
            }
        });
    }

    private static boolean isIntactForAllUsers(Object omsImpl, Class<?> overlayIdClass,
                                               String pkg, String name, String targetPkg) {
        try {
            Object settings = getObjectField(omsImpl, "mSettings");
            if (settings == null) return false;
            int[] users = (int[]) callMethod(settings, "getUsers");
            if (users == null || users.length == 0) return false;

            Object identifier = overlayIdClass
                .getConstructor(String.class, String.class)
                .newInstance(pkg, name);
            for (int userId : users) {
                Object oi = callMethod(settings, "getNullableOverlayInfo", identifier, userId);
                if (oi == null || !getBooleanField(oi, "isFabricated")) {
                    return false;
                }
                String existingTarget = asString(getObjectField(oi, "targetPackageName"));
                String baseCodePath = asString(getObjectField(oi, "baseCodePath"));
                if (!Objects.equals(targetPkg, existingTarget)
                    || baseCodePath == null
                    || !new File(baseCodePath).isFile()) {
                    return false;
                }
            }
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String computeFingerprint(Object overlay, String pkg, String name, String targetPkg) {
        try {
            Object rawEntries = getObjectField(overlay, "entries");
            if (!(rawEntries instanceof List<?> entries)) return null;

            MessageDigest md = MessageDigest.getInstance("SHA-256");
            updateString(md, pkg);
            updateString(md, name);
            updateString(md, targetPkg);
            updateString(md, asString(getObjectField(overlay, "targetOverlayable")));
            updateInt(md, entries.size());

            for (Object entry : entries) {
                if (entry == null) return null;
                if (getObjectField(entry, "binaryData") != null) return null;
                updateString(md, asString(getObjectField(entry, "resourceName")));
                updateInt(md, getIntField(entry, "dataType"));
                updateInt(md, getIntField(entry, "data"));
                updateString(md, asString(getObjectField(entry, "stringData")));
                updateString(md, asString(getObjectField(entry, "configuration")));
            }
            byte[] digest = md.digest();
            StringBuilder hex = new StringBuilder(digest.length * 2);
            for (byte b : digest) {
                hex.append(Character.forDigit((b >>> 4) & 0xf, 16));
                hex.append(Character.forDigit(b & 0xf, 16));
            }
            return hex.toString();
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static String asString(Object value) {
        return value instanceof String s ? s : null;
    }

    private static void updateString(MessageDigest md, String s) {
        if (s == null) {
            md.update((byte) 0);
            return;
        }
        md.update((byte) 1);
        byte[] bytes = s.getBytes(StandardCharsets.UTF_8);
        updateInt(md, bytes.length);
        md.update(bytes);
    }

    private static void updateInt(MessageDigest md, int v) {
        md.update((byte) (v >>> 24));
        md.update((byte) (v >>> 16));
        md.update((byte) (v >>> 8));
        md.update((byte) v);
    }
}

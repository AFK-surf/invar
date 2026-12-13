package dev.invar;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Builds an Android dex metadata ({@code .dm}) archive from an APK's embedded ART baseline profile so
 * {@link android.content.pm.PackageInstaller.Session} self-updates run install-time {@code speed-profile} AOT on
 * Android 12+ instead of falling back to {@code verify}. Pure JDK (no Android SDK dependency) and fail-open.
 */
final class DexMetadata {
    static final String APK_PROFILE_ENTRY = "assets/dexopt/baseline.prof";
    static final String DM_PROFILE_ENTRY = "primary.prof";
    static final int MAX_PROFILE_BYTES = 4 * 1024 * 1024;

    private DexMetadata() {}

    /**
     * Extracts {@link #APK_PROFILE_ENTRY} from {@code apk} and packages it as a single-entry {@code STORED} ZIP
     * containing {@link #DM_PROFILE_ENTRY}. Returns {@code null} on any missing, oversized, invalid, or unreadable
     * input so callers can safely fall back to installing the APK alone.
     */
    static byte[] buildFromApk(File apk) {
        if (apk == null || !apk.isFile()) return null;
        try (ZipFile zf = new ZipFile(apk)) {
            ZipEntry entry = zf.getEntry(APK_PROFILE_ENTRY);
            if (entry == null || entry.isDirectory()) return null;
            long declaredSize = entry.getSize();
            if (declaredSize == 0L || declaredSize > MAX_PROFILE_BYTES) return null;

            int initCap = declaredSize > 0L ? (int) declaredSize : 8192;
            ByteArrayOutputStream raw = new ByteArrayOutputStream(initCap);
            byte[] buf = new byte[8192];
            int total = 0;
            try (InputStream in = zf.getInputStream(entry)) {
                int n;
                while ((n = in.read(buf)) >= 0) {
                    if (n == 0) continue;
                    if (total > MAX_PROFILE_BYTES - n) return null;
                    raw.write(buf, 0, n);
                    total += n;
                }
            }
            byte[] prof = raw.toByteArray();
            if (prof.length < 8
                    || prof[0] != 0x70
                    || prof[1] != 0x72
                    || prof[2] != 0x6F
                    || prof[3] != 0x00
                    || prof[7] != 0x00) {
                return null;
            }

            CRC32 crc = new CRC32();
            crc.update(prof);

            ByteArrayOutputStream out = new ByteArrayOutputStream(prof.length + 128);
            try (ZipOutputStream zos = new ZipOutputStream(out)) {
                ZipEntry dmEntry = new ZipEntry(DM_PROFILE_ENTRY);
                dmEntry.setMethod(ZipEntry.STORED);
                dmEntry.setSize(prof.length);
                dmEntry.setCompressedSize(prof.length);
                dmEntry.setCrc(crc.getValue());
                dmEntry.setTime(0L);
                zos.putNextEntry(dmEntry);
                zos.write(prof);
                zos.closeEntry();
            }
            return out.toByteArray();
        } catch (IOException | RuntimeException ignored) {
            return null;
        }
    }
}

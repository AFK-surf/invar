package dev.invar;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/** Deterministic pure-JDK tests for {@link DexMetadata}. */
public final class DexMetadataTest {
    private static int failures;

    private static void check(String what, boolean ok, String detail) {
        System.out.println((ok ? "ok   " : "FAIL ") + what + (detail.isEmpty() ? "" : ": " + detail));
        if (!ok) failures++;
    }

    private static void writeZip(File out, String entryName, byte[] payload) throws IOException {
        try (ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(out))) {
            if (entryName != null) {
                zos.putNextEntry(new ZipEntry(entryName));
                if (payload != null) zos.write(payload);
                zos.closeEntry();
            }
        }
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        int n;
        while ((n = in.read(buf)) >= 0) out.write(buf, 0, n);
        return out.toByteArray();
    }

    public static void main(String[] args) throws Exception {
        File dir = Files.createTempDirectory("dex-metadata-test").toFile();
        try {
            // 1. Valid baseline.prof (AOSP 8-byte header: "pro\0" magic + "015\0" version) -> single-entry STORED ZIP
            byte[] prof = new byte[] {
                0x70, 0x72, 0x6F, 0x00,       // "pro\0" (kProfileMagic)
                0x30, 0x31, 0x35, 0x00,       // "015\0" (v0_1_5_s)
                0x01, 0x02, 0x03, 0x04, 0x05, (byte) 0xFE, (byte) 0xFF
            };
            File validApk = new File(dir, "valid.apk");
            writeZip(validApk, DexMetadata.APK_PROFILE_ENTRY, prof);

            byte[] dm1 = DexMetadata.buildFromApk(validApk);
            byte[] dm2 = DexMetadata.buildFromApk(validApk);
            check("valid APK produces non-null .dm", dm1 != null, "");
            check("deterministic output across calls", dm1 != null && Arrays.equals(dm1, dm2), "");
            if (dm1 != null) {
                File dmFile = new File(dir, "update.dm");
                Files.write(dmFile.toPath(), dm1);
                try (ZipFile zf = new ZipFile(dmFile)) {
                    check("single entry in .dm", zf.size() == 1, "size=" + zf.size());
                    ZipEntry e = zf.getEntry(DexMetadata.DM_PROFILE_ENTRY);
                    check("entry named primary.prof", e != null, "");
                    if (e != null) {
                        check("entry stored uncompressed", e.getMethod() == ZipEntry.STORED, "method=" + e.getMethod());
                        check("entry size matches", e.getSize() == prof.length && e.getCompressedSize() == prof.length,
                                "size=" + e.getSize() + " compressed=" + e.getCompressedSize());
                        CRC32 crc = new CRC32();
                        crc.update(prof);
                        check("entry CRC matches", e.getCrc() == crc.getValue(),
                                "got=" + e.getCrc() + " want=" + crc.getValue());
                        byte[] got;
                        try (InputStream in = zf.getInputStream(e)) {
                            got = readAll(in);
                        }
                        check("entry bytes match baseline.prof", Arrays.equals(prof, got), "");
                    }
                }
            }

            // 2. APK without assets/dexopt/baseline.prof -> null
            File noProfApk = new File(dir, "no-prof.apk");
            writeZip(noProfApk, "AndroidManifest.xml", "manifest".getBytes(StandardCharsets.UTF_8));
            check("APK without baseline.prof returns null", DexMetadata.buildFromApk(noProfApk) == null, "");

            // 3. Invalid magic / wrong 5-byte "prof\0" / short (<8 bytes) / empty / corrupt / missing / null -> null
            File badMagicApk = new File(dir, "bad-magic.apk");
            writeZip(badMagicApk, DexMetadata.APK_PROFILE_ENTRY, "nope\0015\0extra".getBytes(StandardCharsets.US_ASCII));
            check("bad magic returns null", DexMetadata.buildFromApk(badMagicApk) == null, "");

            File wrongFiveByteMagicApk = new File(dir, "prof-magic.apk");
            writeZip(wrongFiveByteMagicApk, DexMetadata.APK_PROFILE_ENTRY, new byte[] {
                0x70, 0x72, 0x6F, 0x66, 0x00, 0x30, 0x31, 0x35, 0x00
            });
            check("wrong 5-byte prof\\0 magic returns null", DexMetadata.buildFromApk(wrongFiveByteMagicApk) == null, "");

            File badVersionNulApk = new File(dir, "bad-ver.apk");
            writeZip(badVersionNulApk, DexMetadata.APK_PROFILE_ENTRY, new byte[] {
                0x70, 0x72, 0x6F, 0x00, 0x30, 0x31, 0x35, 0x39
            });
            check("non-NUL version terminator returns null", DexMetadata.buildFromApk(badVersionNulApk) == null, "");

            File shortApk = new File(dir, "short.apk");
            writeZip(shortApk, DexMetadata.APK_PROFILE_ENTRY, new byte[] {
                0x70, 0x72, 0x6F, 0x00, 0x30, 0x31, 0x35
            });
            check("short (<8 bytes) profile returns null", DexMetadata.buildFromApk(shortApk) == null, "");

            File emptyEntryApk = new File(dir, "empty-entry.apk");
            writeZip(emptyEntryApk, DexMetadata.APK_PROFILE_ENTRY, new byte[0]);
            check("empty profile entry returns null", DexMetadata.buildFromApk(emptyEntryApk) == null, "");

            File emptyFile = new File(dir, "empty.apk");
            Files.write(emptyFile.toPath(), new byte[0]);
            check("empty file returns null", DexMetadata.buildFromApk(emptyFile) == null, "");

            File corruptFile = new File(dir, "corrupt.apk");
            Files.write(corruptFile.toPath(), "not a zip archive".getBytes(StandardCharsets.UTF_8));
            check("corrupt non-ZIP file returns null", DexMetadata.buildFromApk(corruptFile) == null, "");

            check("missing file returns null", DexMetadata.buildFromApk(new File(dir, "missing.apk")) == null, "");
            check("null file returns null", DexMetadata.buildFromApk(null) == null, "");

            // 4. Entry exceeding MAX_PROFILE_BYTES -> null
            byte[] oversized = new byte[DexMetadata.MAX_PROFILE_BYTES + 1];
            oversized[0] = 0x70;
            oversized[1] = 0x72;
            oversized[2] = 0x6F;
            oversized[3] = 0x00;
            oversized[4] = 0x30;
            oversized[5] = 0x31;
            oversized[6] = 0x35;
            oversized[7] = 0x00;
            File oversizedApk = new File(dir, "oversized.apk");
            writeZip(oversizedApk, DexMetadata.APK_PROFILE_ENTRY, oversized);
            check("oversized profile (>MAX_PROFILE_BYTES) returns null",
                    DexMetadata.buildFromApk(oversizedApk) == null, "");
        } finally {
            File[] files = dir.listFiles();
            if (files != null) {
                for (File f : files) f.delete();
            }
            dir.delete();
        }

        if (failures > 0) {
            System.out.println(failures + " failed");
            System.exit(1);
        }
        System.out.println("DexMetadataTest: ok");
    }
}

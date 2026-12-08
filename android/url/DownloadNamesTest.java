package dev.invar;

import java.nio.charset.StandardCharsets;

/**
 * Runs on a JVM without Android; see scripts/check-android-host.sh. DownloadNames: as download_guard.h
 * (packages/host/tests/browser_settings_test.c, the same cases, byte for byte).
 */
public final class DownloadNamesTest {
    private static int failures;

    private static void expect(String name, Object actual, Object expected) {
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    /** A C string literal's bytes (each char one byte). */
    private static byte[] b(String s) {
        return s.getBytes(StandardCharsets.ISO_8859_1);
    }

    private static String u(String s) {
        return new String(b(s), StandardCharsets.UTF_8);
    }

    public static void main(String[] args) {
        for (String t : new String[] {"https://example.com/a.pdf", "HTTP://Example.com:8080/x?y=1#z", "https://[::1]/f"})
            expect("told " + t, DownloadNames.urlOk(t), true);
        for (String n : new String[] {"blob:https://example.com/0b1c", "data:text/plain,hi", "file:///etc/passwd",
                "javascript:alert(1)", "about:blank", "ftp://example.com/a", "https://", "https:///a",
                "https://user:pw@example.com/a", "https://@example.com/a", "https://exa mple.com/",
                "https://example.com/a b", "https://example.com/a\tb", "https://example.com\\@evil.example/",
                "https://example.com/\u007f", "https:example.com/a", "", null})
            expect("never " + n, DownloadNames.urlOk(n), false);
        String[][] names = {
            {"report.pdf", "report.pdf"},
            {"../../etc/passwd", "passwd"},
            {"..\\..\\Windows\\System32\\evil.dll", "evil.dll"},
            {"C:\\Users\\me\\a.txt", "a.txt"},
            {"..", ""}, {"...", ""}, {". .", ""}, {"", ""}, {"/", ""}, {"a/", ""},
            {".bashrc", "bashrc"},
            {"  name.txt. . ", "name.txt"},
            {"a\u0001b\u001fc\u007fd.txt", "abcd.txt"},
            {"in\tvoice\n.pdf", "invoice.pdf"},
            {"a:b*c?d\"e<f>g|h.txt", "abcdefgh.txt"},
            {"invoice\u00e2\u0080\u00aegpj.exe", "invoicegpj.exe"},
            {"x\u00e2\u0081\u00a6y\u00e2\u0080\u008bz\u00ef\u00bb\u00bf.txt", "xyz.txt"},
            {"a\u00c2\u0085b.txt", "ab.txt"},
            {"caf\u00c3\u00a9 \u00e6\u0097\u00a5\u00e6\u009c\u00ac.txt", "caf\u00c3\u00a9 \u00e6\u0097\u00a5\u00e6\u009c\u00ac.txt"},
            {"bad\u00ff\u00feutf8\u00c0\u00af.txt", "badutf8.txt"},
            {"sur\u00ed\u00a0\u0080rogate.txt", "surrogate.txt"},
        };
        for (String[] c : names) {
            String got = DownloadNames.clean(b(c[0]));
            expect("name " + c[0], got, u(c[1]));
            expect("name twice " + c[0], DownloadNames.clean(got), got);
        }
        expect("null name", DownloadNames.clean((String) null), "");
        expect("NUL ends it", DownloadNames.clean(b("safe.txt\u0000/../../evil")), "safe.txt");
        StringBuilder lng = new StringBuilder();
        for (int i = 0; i < 400; i++) lng.append("\u00e6\u0097\u00a5");
        String cut = DownloadNames.clean(b(lng.toString()));
        byte[] cb = cut.getBytes(StandardCharsets.UTF_8);
        expect("long cut at a character", cb.length == 255 && (cb[252] & 0xFF) == 0xe6, true);
        StringBuilder a = new StringBuilder();
        for (int i = 0; i < 254; i++) a.append('a');
        String dots = DownloadNames.clean(b(a + ".b"));
        expect("long, its end's dot let go", dots.length() == 254 && dots.charAt(253) == 'a', true);
        expect("attachment", DownloadNames.isAttachment("attachment"), true);
        expect("attachment spaced", DownloadNames.isAttachment(" Attachment ; filename=\"a.txt\""), true);
        expect("attachment upper", DownloadNames.isAttachment("ATTACHMENT;filename*=UTF-8''a.txt"), true);
        expect("attachment tabs", DownloadNames.isAttachment("\tattachment\t"), true);
        for (String n : new String[] {null, "", "inline", "attachments", "inline; filename=attachment", "attach", "x-attachment"})
            expect("not attachment " + n, DownloadNames.isAttachment(n), false);
        String[][] urls = {
            {"https://example.com/files/report%20Q4.pdf?sig=abc#x", "report Q4.pdf"},
            {"https://example.com/a/..%2F..%2Fetc%2Fpasswd", "passwd"},
            {"https://example.com/a%5C..%5Cb.exe", "b.exe"},
            {"https://example.com/", ""}, {"https://example.com", ""}, {"https://example.com/dir/", ""},
            {"https://example.com/%00evil%0a.txt", "evil.txt"},
            {"https://example.com/%e2%80%aetxt.exe", "txt.exe"},
            {"https://example.com/100%", "100%"},
            {"https://example.com/a%zz", "a%zz"},
            {"https://example.com/%2e%2e", ""},
            {"mailto:a@example.com", ""},
        };
        for (String[] c : urls) expect("url name " + c[0], DownloadNames.fromUrl(c[0]), c[1]);
        // Content-Disposition: filename* first (RFC 8187), else filename (quoted or a token), then made safe
        expect("cd quoted", DownloadNames.told("https://example.com/x", "attachment; filename=\"a b.pdf\""), "a b.pdf");
        expect("cd token", DownloadNames.told("https://example.com/x", "attachment; filename=a.pdf"), "a.pdf");
        expect("cd ext first", DownloadNames.told("https://example.com/x",
                "attachment; filename=\"plain.txt\"; filename*=UTF-8''%E6%97%A5%E6%9C%AC.txt"), "\u65e5\u672c.txt");
        expect("cd ext latin1", DownloadNames.told("https://example.com/x", "attachment; filename*=iso-8859-1''caf%E9.txt"),
                "caf\u00e9.txt");
        expect("cd ext unknown charset", DownloadNames.told("https://example.com/x",
                "attachment; filename*=x-weird''a.txt; filename=b.txt"), "b.txt");
        expect("cd path", DownloadNames.told("https://example.com/x", "attachment; filename=\"../../etc/passwd\""), "passwd");
        expect("cd escaped quote", DownloadNames.told("https://example.com/x", "attachment; filename=\"a\\\"b.txt\""), "ab.txt");
        expect("cd rlo", DownloadNames.told("https://example.com/x",
                "attachment; filename*=UTF-8''invoice%E2%80%AEgpj.exe"), "invoicegpj.exe");
        expect("cd raw utf8", DownloadNames.told("https://example.com/x", "attachment; filename=\"caf\u00c3\u00a9.txt\""),
                "caf\u00e9.txt");
        expect("cd none: url's", DownloadNames.told("https://example.com/d/r%20Q4.pdf?t=1", null), "r Q4.pdf");
        expect("cd empty after clean: url's", DownloadNames.told("https://example.com/d/r.pdf", "attachment; filename=\"..\""), "r.pdf");
        expect("cd inline no name", DownloadNames.told("https://example.com/d/", "inline"), "");
        expect("blob never told", DownloadNames.told("blob:https://example.com/0b1c", "attachment; filename=a.txt"), null);
        expect("data never told", DownloadNames.told("data:text/plain,hi", null), null);
        expect("userinfo never told", DownloadNames.told("https://u:p@example.com/a.txt", null), null);
        if (failures > 0) {
            System.err.println("DownloadNamesTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("DownloadNamesTest: ok");
    }
}

package dev.invar;

/** Runs on a JVM without Android; see scripts/check-android-host.sh. UrlParts: as url_parts.h and ui's native.pion. */
public final class UrlPartsTest {
    private static int failures;

    private static void expect(String name, Object actual, Object expected) {
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    public static void main(String[] args) {
        // IPv6 in one form
        expect("::1", UrlParts.ip6Canon("::1"), "0:0:0:0:0:0:0:1");
        expect("0:0::1", UrlParts.ip6Canon("0:0::1"), "0:0:0:0:0:0:0:1");
        expect("v4 tail", UrlParts.ip6Canon("::ffff:1.2.3.4"), "0:0:0:0:0:ffff:102:304");
        expect("upper", UrlParts.ip6Canon("FE80::ABCD"), "fe80:0:0:0:0:0:0:abcd");
        for (String bad : new String[] {":::", "1:", "1:2:3:4:5:6:7:8:9", "::1.2.3.04", "g::1", "1::2::3", "fe80::1%eth0"})
            expect("not ipv6 " + bad, UrlParts.ip6Canon(bad), null);
        // zones
        String[] zs = {"App.Example.", "[::1]", "10.0.0.1", "", "bad zone"};
        for (String hit : new String[] {"https://app.example/", "HTTPS://APP.EXAMPLE./cb?code=1", "https://login.app.example:8443/x",
                "https://user:pw@app.example/", "http://[::1]:8080/", "http://[0:0::1]/", "http://10.0.0.1/"})
            expect("in a zone " + hit, UrlParts.inZones(hit, zs), true);
        for (String miss : new String[] {"https://notapp.example/", "https://app.example.evil.example/", "https://evil.example/app.example",
                "https://app.example@evil.example/", "http://110.0.0.1/", "mailto:a@app.example", "myapp://app.example/", "http://[::2]/", ""})
            expect("in no zone " + miss, UrlParts.inZones(miss, zs), false);
        String[] ipz = {"10.0.0.2", "[0:0::1]", "0.0.1", "b\u00fccher.example"};
        expect("IP zone no suffix", UrlParts.inZones("http://a.10.0.0.2/", ipz), false);
        expect("IP zone itself", UrlParts.inZones("http://10.0.0.2/", ipz), true);
        expect("non-standard IPv4 zone none", UrlParts.inZones("http://0.0.1/", ipz), false);
        expect("non-ASCII zone none", UrlParts.inZones("https://xn--bcher-kva.example/", ipz), false);
        expect("punycode kept", UrlParts.hostCanon("XN--BCHER-KVA.example"), "xn--bcher-kva.example");
        expect("leading zero IPv4", UrlParts.hostCanon("010.0.0.1"), null);
        expect("3-part IPv4", UrlParts.hostCanon("1.2.3"), null);
        expect("IPv6 zone any form", UrlParts.inZones("http://[::1]/", ipz), true);
        // what a log says
        expect("said https", UrlParts.said("https://u:p@Example.com:8443/p?code=secret#f"), "https://example.com:8443");
        expect("said app", UrlParts.said("myapp://return/path?token=secret"), "myapp://return");
        expect("said mailto", UrlParts.said("mailto:someone@example.com?subject=x"), "mailto:");
        expect("said none", UrlParts.said("no scheme here"), "-");
        expect("said bad host", UrlParts.said("https://ex%41mple.com/x"), "https://-");
        expect("said bad port", UrlParts.said("https://a.example:80x/"), "https://-");
        expect("said v6", UrlParts.said("https://[0:0::1]:8080/p?q"), "https://[0:0:0:0:0:0:0:1]:8080");
        // partitions
        expect("partition ok", UrlParts.partitionOk("alice@example.com"), true);
        expect("partition NUL", UrlParts.partitionOk("a\u0000b"), false);
        expect("partition DEL", UrlParts.partitionOk("a\u007fb"), false);
        expect("partition LF", UrlParts.partitionOk("a\nb"), false);
        if (failures > 0) {
            System.err.println("UrlPartsTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("ok   UrlParts: IPv6 forms, zones, IP zones, log redaction, partitions");
    }
}

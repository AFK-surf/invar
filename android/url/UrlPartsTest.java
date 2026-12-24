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
        // the system event for a link nothing took: which one, and nothing secret or that JSON would escape
        expect("failed app", UrlParts.failed("myapp://back"), "{\"url_failed\":true,\"url_said\":\"myapp://back\"}");
        expect("failed https", UrlParts.failed("https://u:p@Example.com/cb?code=secret#f"), "{\"url_failed\":true,\"url_said\":\"https://example.com\"}");
        expect("failed quote", UrlParts.failed("https://a\"b\\c/x"), "{\"url_failed\":true,\"url_said\":\"https://-\"}");
        expect("failed no scheme", UrlParts.failed("a \"b\""), "{\"url_failed\":true,\"url_said\":\"-\"}");
        // partitions
        expect("partition ok", UrlParts.partitionOk("alice@example.com"), true);
        expect("partition NUL", UrlParts.partitionOk("a\u0000b"), false);
        expect("partition DEL", UrlParts.partitionOk("a\u007fb"), false);
        expect("partition LF", UrlParts.partitionOk("a\nb"), false);
        // a surrogate alone is no character (its UTF-8 a "?": two such partitions one profile); a pair is one
        for (String bad : new String[] {"a\uD800", "a\uD801", "\uDC00a", "a\uD800b", "\uDBFF\uDBFF\uDC00\uDC00x"})
            expect("partition lone surrogate " + bad.length(), UrlParts.partitionOk(bad), false);
        expect("partition pair (emoji)", UrlParts.partitionOk("acct-\uD83D\uDE00"), true);
        expect("partition two pairs", UrlParts.partitionOk("\uD83D\uDE00\uD83D\uDE01"), true);
        expect("pairs hash apart", BrowserProfiles.keepName("acct-\uD83D\uDE00").equals(BrowserProfiles.keepName("acct-\uD83D\uDE01")), false);
        expect("lone surrogate settings refused", BrowserSettings.parse("{\"partition\":\"a\\ud800\"}"), null);
        expect("pair settings read", BrowserSettings.parse("{\"partition\":\"a\\ud83d\\ude00\"}").partition, "a\uD83D\uDE00");
        // ends in a number: a standard IPv4 address or none
        for (String bad : new String[] {"0x7f000001", "0x7f.0.0.1", "foo.0x1", "foo.0x", "foo.123", "1.2.3.4.5", "1.2.3.0x4"})
            expect("ends in a number " + bad, UrlParts.hostCanon(bad), null);
        expect("hex-looking name", UrlParts.hostCanon("foo.0xg"), "foo.0xg");
        expect("name ending in letters", UrlParts.hostCanon("a1.b2"), "a1.b2");
        // a browser's settings: strict RFC 8259, read whole
        BrowserSettings ok = BrowserSettings.parse("{\"partition\":\"alice@example.com\",\"leave_zones\":[\"app.example\",\"\",\"b.example\"],\"x\":[1,-2.5e3,true,null,{}]}");
        expect("settings read", ok != null && ok.partition.equals("alice@example.com") && ok.zones.length == 2, true);
        expect("empty object", BrowserSettings.parse(" {} ") != null && BrowserSettings.parse("{}").partition.isEmpty(), true);
        expect("download true", BrowserSettings.parse("{\"download\":true}") != null, true);
        expect("download false", BrowserSettings.parse("{\"partition\":\"a\",\"download\":false}") != null, true);
        for (String bad : new String[] {"{\"download\":1}", "{\"download\":\"yes\"}", "{\"download\":\"true\"}",
                "{\"download\":null}", "{\"download\":[]}", "{\"download\":{}}", "{\"download\":0}",
                "{\"media_ask\":1}", "{\"media_ask\":\"true\"}", "{\"media_ask\":null}", "{\"media_ask\":[]}"})
            expect("download/media_ask refused: " + bad, BrowserSettings.parse(bad), null);
        BrowserSettings ma = BrowserSettings.parse("{\"media_ask\":true}");
        expect("media_ask true", ma != null && ma.mediaAsk, true);
        BrowserSettings maf = BrowserSettings.parse("{\"media_ask\":false}");
        expect("media_ask false", maf != null && !maf.mediaAsk, true);
        int[] ma1 = BrowserSettings.parseMediaAnswer("1:0");
        expect("media answer 1:0", ma1 != null && ma1[0] == 1 && ma1[1] == 0, true);
        int[] ma2 = BrowserSettings.parseMediaAnswer("2147483647:1");
        expect("media answer max:1", ma2 != null && ma2[0] == Integer.MAX_VALUE && ma2[1] == 1, true);
        for (String bad : new String[] {null, "", "0:1", "-1:1", "01:1", "2147483648:1", "1:2", "1:", "1:1 ", " 1:1"})
            expect("media answer refused: " + bad, BrowserSettings.parseMediaAnswer(bad), null);
        expect("escapes", BrowserSettings.parse("{\"partition\":\"a\\/b\\\\c\\\"d\\u00e9\"}").partition, "a/b\\c\"d\u00e9");
        for (String bad : new String[] {
                "", "not json", "{'partition':'alice'}", "{partition:\"alice\"}", "{\"partition\":\"alice\"} // c",
                "/* c */ {}", "{\"partition\":\"alice\"} x", "{\"partition\":\"alice\"}{}", "[\"alice\"]", "\"alice\"",
                "{\"partition\":1}", "{\"partition\":null}", "{\"partition\":[\"a\"]}", "{\"leave_zones\":\"app.example\"}",
                "{\"leave_zones\":[\"a.example\",2]}", "{\"leave_zones\":[null]}", "{\"partition\":\"a\\u0000b\"}",
                "{\"partition\":\"a\\u007fb\"}", "{\"partition\":\"a\\nb\"}", "{\"partition\":\"a\tb\"}",
                "{\"partition\":\"a\\qb\"}", "{\"partition\":\"a\\xb\"}", "{\"partition\":\"a\\'b\"}", "{\"partition\":\"a\\u12\"}",
                "{\"partition\":\"alice\"", "{\"partition\":\"alice\",}", "{\"x\":[1,]}", "{\"x\":01}", "{\"x\":+1}", "{\"x\":.5}",
                "{\"x\":NaN}", "{\"x\":True}", "{\"partition\":\"a\u0000b\"}"})
            expect("settings refused: " + bad, BrowserSettings.parse(bad), null);
        // a page's or a site's link left by: told only with a scheme, no control character, none of the page's own
        for (String fine : new String[] {"https://example.com/x?y#z", "HTTP://EXAMPLE.COM/", "mailto:a@example.com", "tel:+15550100",
                "myapp://return?code=1", "https://page.demo.invalid.evil.example/"})
            expect("leave ok " + fine, UrlParts.leaveOk(fine, "https://page.demo.invalid"), true);
        for (String refused : new String[] {null, "", "file:///etc/passwd", "FILE:///etc/passwd", "File:/x", "javascript:alert(1)",
                "JavaScript:alert(1)", "data:text/html,x", "DATA:,x", "blob:https://example.com/1", "about:blank", "ABOUT:srcdoc",
                "no scheme", "//example.com/", ":x", "1http://x/", "ht tp://x/", "https://exa\nmple.com/",
                "https://example.com/\u0000", "https://example.com/\u007f", "https://example.com/\t",
                "https://page.demo.invalid", "https://page.demo.invalid/", "HTTPS://PAGE.DEMO.INVALID/x?y", "https://page.demo.invalid?q",
                "https://page.demo.invalid#f", "https://page.demo.invalid:443/",
                "http://page.demo.invalid/", "https://user@page.demo.invalid/", "https://u:p@page.demo.invalid:8443/x",
                "https://page.demo.invalid./", "https://page.demo.invalid\\path", "HTTPS://Page.Demo.Invalid",
                "http://PAGE.demo.invalid.:80", "https:page.demo.invalid", "https://ex%41mple.com/", "https://[::1/",
                "\u212Aa:x", "h\u212A://x/"})
            expect("leave refused " + refused, UrlParts.leaveOk(refused, "https://page.demo.invalid"), false);
        expect("leave own scheme", UrlParts.leaveOk("demo-preview://svc/x", "demo-preview:"), false);
        expect("leave own scheme any case", UrlParts.leaveOk("DEMO-Preview://other/", "demo-preview:"), false);
        expect("leave another scheme", UrlParts.leaveOk("demo-previewx://svc/", "demo-preview:"), true);
        expect("leave https beside a scheme", UrlParts.leaveOk("https://page.demo.invalid/", "demo-preview:"), true);
        expect("leave ipv6", UrlParts.leaveOk("https://[::1]/", "https://page.demo.invalid"), true);
        expect("leave ipv4", UrlParts.leaveOk("https://10.0.0.1:8/", "https://page.demo.invalid"), true);
        expect("leave app scheme of its host", UrlParts.leaveOk("myapp://page.demo.invalid/", "https://page.demo.invalid"), true);
        expect("leave no own", UrlParts.leaveOk("https://page.demo.invalid/", null), true);
        // an unbridged site's frames: its own https pages, about:blank, about:srcdoc and blob: alone (url_parts.h's
        // mb_site_unbridged_local_url the same)
        for (String fine : new String[] {"about:blank", "about:blank?q=1", "about:blank#h", "ABOUT:BLANK", "about:srcdoc",
                "about:srcdoc?a=1", "about:srcdoc#b", "About:Srcdoc", "blob:null/1234", "BLOB:https://site.invar.invalid/1"})
            expect("site local " + fine, UrlParts.siteUnbridgedLocalUrl(fine), true);
        for (String bad : new String[] {"", "about:", "about:blank2", "about:blank/x", "about:srcdoc2", "about:srcdoc/x",
                "about:settings", "about:config", "blob:", "https://attacker.example/", "http://example.com/",
                "file:///etc/passwd", "data:text/html,x", "javascript:alert(1)", "ftp://a", "ws://a", "wss://a",
                "mailto:a@example.com", "about:blank\n", "blob:null/a\r", "about:blank\u0001", "blob:null/a\u007f",
                " about:blank", "about:blan\u212a", "\u0130about:blank", "blob\u0131:x"})
            expect("site not local " + bad, UrlParts.siteUnbridgedLocalUrl(bad), false);
        expect("site local null", UrlParts.siteUnbridgedLocalUrl(null), false);
        String own = "example.com";
        for (String fine : new String[] {"https://example.com", "https://example.com/", "https://example.com/doc?q#f",
                "https://example.com?q", "https://example.com#f", "https://example.com:443/x",
                "HTTPS://EXAMPLE.COM/x", "https://Example.Com./x"})
            expect("site own " + fine, UrlParts.siteOwnHttpsUrl(fine, own), true);
        for (String bad : new String[] {"http://example.com/", "https://example.com:8443/", "https://example.com:0/",
                "https://example.com:44x/", "https://example.com:/", "https://user@example.com/",
                "https://u:p@example.com/", "https://evil.example@example.com/", "https://example.com\\@evil.example/",
                "https://example.com\\x", "https://example.com.evil.example/", "https://evil.example.com/",
                "https://xexample.com/", "https://example.com\n/", "https://example.com/\u007f",
                "https://ex\u0130mple.com/", "https:example.com/", "https:///example.com/", "",
                "blob:https://example.com/1", "\u017fttps://example.com/"})
            expect("site not own " + bad, UrlParts.siteOwnHttpsUrl(bad, own), false);
        expect("site own null", UrlParts.siteOwnHttpsUrl(null, own), false);
        expect("site own no host", UrlParts.siteOwnHttpsUrl("https://example.com/", null), false);
        expect("site own bad host", UrlParts.siteOwnHttpsUrl("https://bad host/", "bad host"), false);
        if (failures > 0) {
            System.err.println("UrlPartsTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("ok   UrlParts: IPv6 forms, zones, IP zones, log redaction, partitions, leave, unbridged site frames");
    }
}

package dev.invar;

/**
 * Runs on a JVM without Android; see scripts/check-android-host.sh. BrowserSettings: as browser_settings.h
 * (packages/host/tests/browser_settings_test.c, the same cases) and ui's browser_settings.
 */
public final class BrowserSettingsTest {
    private static int failures;

    private static void expect(String name, Object actual, Object expected) {
        if (!java.util.Objects.equals(actual, expected)) {
            System.err.println("FAIL " + name + ": got " + actual + ", expected " + expected);
            failures++;
        }
    }

    public static void main(String[] args) {
        BrowserSettings o = BrowserSettings.parse(
                "{\"partition\":\"alice\",\"persistent\":true,\"open_tab\":true,\"hover\":false,\"bg\":4294967295}");
        expect("opts read", o != null && o.persistent && o.openTab && !o.hover && !o.download && o.hasBg
                && o.bg == 0xFFFFFFFFL, true);
        o = BrowserSettings.parse("{\"download\":true}");
        expect("download read", o != null && o.download && !o.openTab && !o.persistent && !o.hasBg, true);
        o = BrowserSettings.parse("{\"bg\":0}");
        expect("bg 0", o != null && o.hasBg && o.bg == 0 && !o.persistent, true);
        o = BrowserSettings.parse("{\"leave_zones\":[\"a.example\"]}");
        expect("no opts", o != null && !o.hasBg && !o.openTab && !o.hover && !o.download, true);
        expect("dialog opt in", BrowserSettings.parse("{\"dialog_ask\":true}").dialogAsk, true);
        expect("dialog default", BrowserSettings.parse("{}").dialogAsk, false);
        expect("dialog type", BrowserSettings.parse("{\"dialog_ask\":1}") == null, true);
        o = BrowserSettings.parse("{\"background_playback\":true,\"muted\":true}");
        expect("background_playback & muted", o != null && o.backgroundPlayback && o.muted, true);
        o = BrowserSettings.parse("{}");
        expect("background_playback & muted default", o != null && !o.backgroundPlayback && !o.muted, true);
        expect("background_playback type", BrowserSettings.parse("{\"background_playback\":1}") == null, true);
        expect("muted type", BrowserSettings.parse("{\"muted\":\"true\"}") == null, true);
        BrowserSettings.DialogAnswer answer = BrowserSettings.parseDialogAnswer(
                "{\"ask\":2147483647,\"accept\":true,\"text\":\"雪:\\\"\\n🚀\"}");
        expect("dialog reply", answer != null && answer.ask == Integer.MAX_VALUE && answer.accept
                && "雪:\"\n🚀".equals(answer.text), true);
        for (String bad : new String[] {"{\"ask\":0,\"accept\":true,\"text\":\"\"}",
                "{\"ask\":1,\"accept\":1,\"text\":\"\"}", "{\"ask\":1,\"accept\":true,\"text\":\"\\u0000\"}",
                "{\"ask\":1,\"ask\":2,\"accept\":true,\"text\":\"\"}", "{\"ask\":1,\"accept\":true,\"text\":\"\"}x"})
            expect("bad dialog reply", BrowserSettings.parseDialogAnswer(bad) == null, true);
        o = BrowserSettings.parse("{\"media_ask\":true,\"open_tab\":true}");
        expect("media_ask with the rest", o != null && o.mediaAsk && o.openTab && !o.download && o.userAgentApp.isEmpty(), true);
        o = BrowserSettings.parse("{\"user_agent_app\":\"Version/18.4 Safari/605.1.15\"}");
        expect("user_agent_app read", o != null && "Version/18.4 Safari/605.1.15".equals(o.userAgentApp), true);
        o = BrowserSettings.parse("{\"user_agent_app\":\"\"}");
        expect("user_agent_app empty", o != null && o.userAgentApp.isEmpty(), true);
        StringBuilder sb256 = new StringBuilder();
        for (int i = 0; i < 256; i++) sb256.append('a');
        o = BrowserSettings.parse("{\"user_agent_app\":\"" + sb256 + "\"}");
        expect("user_agent_app 256", o != null && o.userAgentApp.length() == 256, true);
        expect("user_agent_app 257 refused", BrowserSettings.parse("{\"user_agent_app\":\"" + sb256 + "a\"}"), null);
        o = BrowserSettings.parse("{\"hover\":true}");
        expect("hover read", o != null && o.hover, true);
        // persistent: a named partition's alone
        expect("persistent, no partition", BrowserSettings.parse("{\"persistent\":true}").persistent, false);
        expect("persistent, default partition",
                BrowserSettings.parse("{\"partition\":\"\",\"persistent\":true}").persistent, false);
        expect("persistent false", BrowserSettings.parse("{\"partition\":\"a\",\"persistent\":false}").persistent, false);
        for (String bad : new String[] {"{\"persistent\":1}", "{\"persistent\":\"true\"}", "{\"open_tab\":null}",
                "{\"hover\":[]}", "{\"bg\":-1}", "{\"bg\":1.5}", "{\"bg\":1e3}", "{\"bg\":4294967296}",
                "{\"bg\":99999999999}", "{\"bg\":\"#fff\"}", "{\"bg\":true}", "{\"bg\":+1}", "{\"download\":1}",
                "{\"download\":\"yes\"}", "{\"bg\":null}", "{\"bg\":01}", "{\"bg\":-0}", "{\"open_tab\":0}",
                "{\"hover\":\"false\"}", "{\"persistent\":null}", "{\"media_ask\":1}", "{\"media_ask\":\"true\"}",
                "{\"user_agent_app\":1}", "{\"user_agent_app\":null}", "{\"user_agent_app\":[\"Safari\"]}",
                "{\"user_agent_app\":\"Caf\\u00e9/1.0\"}", "{\"user_agent_app\":\"Bad\\nUA\"}"})
            expect("opts refused: " + bad, BrowserSettings.parse(bad), null);
        // a control character anywhere, raw or escaped (mb_text_has_control): in any field, between tokens too
        for (String bad : new String[] {"{\"leave_zones\":[\"a\\nb\"]}", "{\"x\":\"\\u0001\"}", "{\"x\":\"\\u007F\"}",
                "{\"x\":\"\\t\"}", "{\n}", "{\"partition\":\"a\"}\r", "{\"x\":\"\\b\"}", "{\"x\":\"\\f\"}",
                "{\"x\":\"a\u007fb\"}"})
            expect("control refused: " + bad.replace("\n", "\\n").replace("\r", "\\r"), BrowserSettings.parse(bad), null);
        // an escaped backslash is no escape of a control character
        expect("escaped backslash then n", BrowserSettings.parse("{\"x\":\"\\\\n\"}") != null, true);
        expect("u0080 kept", BrowserSettings.parse("{\"partition\":\"\\u0080\"}") != null, true);
        // colours: 0xRRGGBBAA as Android's 0xAARRGGBB
        expect("argb white", BrowserSettings.argb(0xFFFFFFFFL), 0xFFFFFFFF);
        expect("argb dark", BrowserSettings.argb(0x1C1C1EFFL), 0xFF1C1C1E);
        expect("argb clear red", BrowserSettings.argb(0xFF000000L), 0x00FF0000);
        expect("colour digits", BrowserSettings.colour(new BrowserSettings.Num("471604479")), 471604479L);
        expect("colour too long", BrowserSettings.colour(new BrowserSettings.Num("00000000001")), -1L);
        expect("colour empty", BrowserSettings.colour(new BrowserSettings.Num("")), -1L);
        expect("colour sign", BrowserSettings.colour(new BrowserSettings.Num("-1")), -1L);
        expect("colour not a number", BrowserSettings.colour("12"), -1L);
        // a site's settings (kind 3): `media_ask` / `bridged` true or false, as browser_settings.h's mb_site_settings_opts
        expect("site media_ask true", BrowserSettings.siteMediaAsk("{\"media_ask\":true}"), 1);
        expect("site media_ask false", BrowserSettings.siteMediaAsk(" {\"media_ask\":false} "), 0);
        expect("site empty", BrowserSettings.siteMediaAsk("{}"), 0);
        expect("site settings default", BrowserSettings.siteSettings("{}"), 0);
        expect("site settings unbridged", BrowserSettings.siteSettings("{\"bridged\":false}"), 2);
        expect("site settings bridged true", BrowserSettings.siteSettings("{\"bridged\":true}"), 0);
        expect("site settings both", BrowserSettings.siteSettings("{\"media_ask\":true,\"bridged\":false}"), 3);
        for (String bad : new String[] {"{\"media_ask\":1}", "{\"media_ask\":\"true\"}", "{\"bridged\":0}",
                "{\"bridged\":\"false\"}", "{\"media_ask\":true,\"x\":1}", "{\"partition\":\"a\"}", "[true]",
                "{\"media_ask\":true}x", "{bad", "", "null", "{\"media_ask\":true}\n{}"})
            expect("site refused: " + bad.replace("\n", "\\n"), BrowserSettings.siteSettings(bad), -1);
        expect("site null refused", BrowserSettings.siteSettings(null), -1);
        // a page's settings (kind 7): `media_needs_tap` true or false, as browser_settings.h's mb_page_settings_opts
        expect("page needs a tap", BrowserSettings.pageNeedsTap("{\"media_needs_tap\":true}"), 1);
        expect("page needs none", BrowserSettings.pageNeedsTap(" {\"media_needs_tap\":false} "), 0);
        expect("page default", BrowserSettings.pageNeedsTap("{}"), 0);
        for (String bad : new String[] {"{\"media_needs_tap\":1}", "{\"media_needs_tap\":\"true\"}",
                "{\"media_needs_tap\":true,\"x\":1}", "{\"media_ask\":true}", "[true]", "{\"media_needs_tap\":true}x",
                "{bad", "", "null"})
            expect("page refused: " + bad, BrowserSettings.pageNeedsTap(bad), -1);
        expect("page null refused", BrowserSettings.pageNeedsTap(null), -1);
        // a browser's opt-in bridge: `bridge` true or false, `preload_b64` as browser_bridge.h decodes it (the same
        // cases as browser_settings_test.c); neither asked, none
        o = BrowserSettings.parse("{}");
        expect("bridge default", o != null && !o.bridge && o.preload.isEmpty(), true);
        expect("scroll default", o != null && !o.scroll, true);
        o = BrowserSettings.parse("{\"scroll\":true}");
        expect("scroll opt-in", o != null && o.scroll, true);
        expect("scroll invalid type", BrowserSettings.parse("{\"scroll\":1}"), null);
        o = BrowserSettings.parse("{\"bridge\":true}");
        expect("bridge read", o != null && o.bridge && o.preload.isEmpty(), true);
        o = BrowserSettings.parse("{\"bridge\":false,\"preload_b64\":\"YWxlcnQoMSk=\"}");
        expect("preload read", o != null && !o.bridge && "alert(1)".equals(o.preload), true);
        o = BrowserSettings.parse("{\"bridge\":true,\"preload_b64\":\"YQoJYiJjXGQNCg==\"}");
        expect("preload multi-line", o != null && o.bridge && "a\n\tb\"c\\d\r\n".equals(o.preload), true);
        o = BrowserSettings.parse("{\"preload_b64\":\"w6nigJTwnYSe\"}");
        expect("preload UTF-8", o != null && "\u00e9\u2014\ud834\udd1e".equals(o.preload), true);
        o = BrowserSettings.parse("{\"preload_b64\":\"Lz8\\/\"}");
        expect("preload escaped slash", o != null && "/??".equals(o.preload), true);
        o = BrowserSettings.parse("{\"preload_b64\":\"\"}");
        expect("preload empty is none", o != null && o.preload.isEmpty(), true);
        expect("no isolated world requested", BrowserSettings.parse("{\"isolated_bridge\":false,\"isolated_preload_b64\":\"\"}") != null, true);
        for (String bad : new String[] {"{\"isolated_bridge\":true}", "{\"isolated_bridge\":1}",
                "{\"isolated_preload_b64\":null}", "{\"bridge\":true,\"isolated_preload_b64\":\"YQ==\"}"})
            expect("isolated scripts unsupported", BrowserSettings.parse(bad), null);
        for (String bad : new String[] {"{\"bridge\":1}", "{\"bridge\":\"true\"}", "{\"bridge\":null}", "{\"bridge\":[]}",
                "{\"preload_b64\":1}", "{\"preload_b64\":null}", "{\"preload_b64\":true}", "{\"preload_b64\":[\"YQ==\"]}",
                "{\"preload_b64\":\"YQ\"}", "{\"preload_b64\":\"YWx\"}", "{\"preload_b64\":\"YW-x\"}",
                "{\"preload_b64\":\"YW_x\"}", "{\"preload_b64\":\"YQ==YQ==\"}", "{\"preload_b64\":\"=YQ=\"}",
                "{\"preload_b64\":\"Y Q==\"}", "{\"preload_b64\":\"Y===\"}", "{\"preload_b64\":\"====\"}",
                "{\"preload_b64\":\"YQ=a\"}", "{\"preload_b64\":\"YR==\"}", "{\"preload_b64\":\"w6l=\"}",
                "{\"preload_b64\":\"AA==\"}", "{\"preload_b64\":\"YQBi\"}", "{\"preload_b64\":\"gA==\"}",
                "{\"preload_b64\":\"/w==\"}", "{\"preload_b64\":\"wIA=\"}", "{\"preload_b64\":\"4ICv\"}",
                "{\"preload_b64\":\"7aCA\"}", "{\"preload_b64\":\"9JCAgA==\"}", "{\"preload_b64\":\"w6\\/igA==\"}",
                "{\"preload_b64\":\"4oA=\"}"})
            expect("bridge refused: " + bad, BrowserSettings.parse(bad), null);
        StringBuilder big = new StringBuilder();
        for (int i = 0; i < 87381; i++) big.append("YWFh");
        String at = BrowserSettings.preloadDecode(big + "YQ==");
        expect("preload 256 KiB", at != null && at.length() == BrowserSettings.PRELOAD_MAX, true);
        expect("preload past 256 KiB", BrowserSettings.preloadDecode(big + "YWE="), null);
        expect("preload null", BrowserSettings.preloadDecode(null), null);
        if (failures > 0) {
            System.err.println("BrowserSettingsTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("BrowserSettingsTest: ok");
    }
}

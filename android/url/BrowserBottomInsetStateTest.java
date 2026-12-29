package dev.invar;

import java.util.ArrayList;
import java.util.List;

/** Pure-JDK unit tests for BrowserBottomInsetState (normalization, buffering, dedup, navigation, scale, close, fallback). */
public final class BrowserBottomInsetStateTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        // 1. Normalization of negative, NaN, Inf, -0.0, and positive values.
        check(BrowserBottomInsetState.normalize(0.0) == 0.0, "0 -> 0");
        check(BrowserBottomInsetState.normalize(-0.0) == 0.0, "-0 -> 0");
        check(BrowserBottomInsetState.normalize(-24.0) == 0.0, "negative -> 0");
        check(BrowserBottomInsetState.normalize(Double.NaN) == 0.0, "NaN -> 0");
        check(BrowserBottomInsetState.normalize(Double.POSITIVE_INFINITY) == 0.0, "+Inf -> 0");
        check(BrowserBottomInsetState.normalize(Double.NEGATIVE_INFINITY) == 0.0, "-Inf -> 0");
        check(BrowserBottomInsetState.normalize(88.5) == 88.5, "positive preserved");

        // 2. Script structure: flow + absolute fallback + adoptedStyleSheets re-attach + observer teardown at 0.
        String js88 = BrowserBottomInsetState.buildScript(88.0);
        check(js88.contains("position:static!important"), "flow mode rule");
        check(js88.contains("position:absolute!important"), "absolute fallback rule");
        check(js88.contains("indexOf(s.sheet)<0"), "adoptedStyleSheets re-attach guard");
        check(js88.contains("ResizeObserver") && js88.contains("MutationObserver"), "dynamic growth observers");
        check(js88.contains("st.ro.disconnect()") && js88.contains("st.mo.disconnect()") && js88.contains("st.ma.disconnect()"),
                "clean observer teardown");
        check(js88.contains("Math.abs(el.scrollHeight-(s.end+s.p))>1"), "fractional cssPx scroll tolerance");
        check(js88.contains("var sy=el.scrollTop;") && js88.contains("el.scrollTo({top:sy,left:el.scrollLeft,behavior:'instant'});"),
                "scrollTop preserved across fit, at once on a smooth-scrolling page too");
        check(js88.contains("if(still(el)){"), "a root that nothing can scroll is left as it is");
        check(js88.contains("owned('::after')"), "a page's own html::after is left as it is");
        check(js88.contains("if(s.ro&&!s.bodyRo&&d.body){s.ro.observe(d.body);s.bodyRo=true;}"), "late body ResizeObserver attach");

        // 3. Pre-creation buffering: setBottomInset before webReady stores value and applies on first page ready.
        List<String> scripts = new ArrayList<>();
        BrowserBottomInsetState.Sink sink = scripts::add;
        BrowserBottomInsetState st = new BrowserBottomInsetState();
        st.setBottomInset(88.0, sink);
        check(st.currentDp() == 88.0, "buffered dp");
        check(scripts.isEmpty(), "no evalJs before webReady");

        st.onWebReady();
        st.onPageReady(sink);
        check(scripts.size() == 1 && scripts.get(0).contains("(88.000);"), "applied 88 on page ready");

        // In-flight navigation: onPageReady re-applies idempotently even if setBottomInset ran before commit.
        st.onPageReady(sink);
        check(scripts.size() == 2 && scripts.get(1).contains("(88.000);"), "onPageReady idempotently re-applies on commit/finish");

        // 4. Dynamic updates: 88 -> 88 (dedup) -> 24 -> 0 -> -5 (clamped dedup).
        st.setBottomInset(88.0, sink);
        check(scripts.size() == 2, "duplicate 88 deduped");
        st.setBottomInset(24.0, sink);
        check(scripts.size() == 3 && scripts.get(2).contains("(24.000);"), "88 -> 24");
        st.setBottomInset(0.0, sink);
        check(scripts.size() == 4 && scripts.get(3).contains("(0);"), "24 -> 0 removes sheet & observers");
        st.setBottomInset(-10.0, sink);
        check(scripts.size() == 4, "negative clamps to 0 and dedups");
        st.setBottomInset(Double.NaN, sink);
        check(scripts.size() == 4, "NaN clamps to 0 and dedups");

        // 5. Navigation: onPageStarted + onPageReady skips zero inset, re-applies non-zero inset.
        st.onPageStarted();
        st.onPageReady(sink);
        check(scripts.size() == 4, "zero inset skips evalJs on new navigation");

        st.setBottomInset(64.0, sink);
        check(scripts.size() == 5 && scripts.get(4).contains("(64.000);"), "0 -> 64");
        st.onPageStarted();
        st.onPageReady(sink);
        check(scripts.size() == 6 && scripts.get(5).contains("(64.000);"), "re-applied 64 after navigation");

        // 6. Scale change recalculates CSS px (dp / scale).
        st.setScale(2.0f, sink);
        check(scripts.size() == 7 && scripts.get(6).contains("(32.000);"), "scale 2.0 -> 32 CSS px");
        st.setScale(2.0f, sink);
        check(scripts.size() == 7, "same scale deduped");

        // 7. Post-close suppression: all calls become safe no-ops.
        st.close();
        st.setBottomInset(100.0, sink);
        st.setScale(1.0f, sink);
        st.onPageStarted();
        st.onPageReady(sink);
        check(scripts.size() == 7, "no evalJs after close");

        System.out.println("BrowserBottomInsetStateTest: ok");
    }
}

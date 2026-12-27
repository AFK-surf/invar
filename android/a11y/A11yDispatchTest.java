package dev.invar;

import android.content.Context;
import android.view.ViewParent;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityManager;

import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;

/**
 * Verifies that {@link A11y#dispatchContentChanged()} and {@link A11y#send(int, int)} skip event allocation and
 * {@code ViewParent.requestSendAccessibilityEvent} whenever {@link AccessibilityManager} is missing or disabled
 * (including when {@code INVAR_A11Y=1} keeps tree building enabled), and continue delivering events when enabled.
 * Run by scripts/check-android-host.sh on a plain JVM using stubs under android/a11y/stubs ahead of android.jar.
 */
public final class A11yDispatchTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static final class TestContext extends Context {
        AccessibilityManager manager;

        @Override
        public Object getSystemService(String name) {
            if (ACCESSIBILITY_SERVICE.equals(name)) return manager;
            return null;
        }
    }

    private static final class Harness {
        final TestContext ctx = new TestContext();
        final MBView view = new MBView(ctx);
        final A11y a11y = new A11y(view);
        final List<AccessibilityEvent> sent = new ArrayList<>();
        final ViewParent parent = (ViewParent) Proxy.newProxyInstance(
                ViewParent.class.getClassLoader(),
                new Class<?>[] { ViewParent.class },
                (proxy, method, args) -> {
                    if ("requestSendAccessibilityEvent".equals(method.getName())) {
                        AccessibilityManager am = ctx.manager;
                        if (am == null || !am.isEnabled()) {
                            throw new IllegalStateException("Accessibility off. Did you forget to check that?");
                        }
                        sent.add((AccessibilityEvent) args[1]);
                        return true;
                    }
                    return null;
                });

        Harness() {
            view.setParentForTest(parent);
        }

        void reset() {
            sent.clear();
            AccessibilityEvent.obtainedCount = 0;
        }
    }

    private static void checkFieldText() {
        A11y.Node field = new A11y.Node();
        field.role = "TextField";
        check(field.fieldText().isEmpty() && !field.showingHint(), "no hint for an unnamed empty field");
        field.label = "Search";
        check(field.fieldText().equals("Search") && field.showingHint(), "empty field shows its hint");
        check(field.value.isEmpty(), "the hint is never an edit");
        for (String value : new String[] { "apple", " ", "Search" }) {
            field.value = value;
            check(field.fieldText().equals(value) && !field.showingHint(), "entered text takes precedence");
        }
        field.value = "";
        check(field.fieldText().equals("Search") && field.showingHint(), "clearing brings the hint back");
    }

    public static void main(String[] args) {
        checkFieldText();
        Harness h = new Harness();

        // 1. INVAR_A11Y=1 with null AccessibilityManager: tree stays readable, dispatch is suppressed.
        Env.values.put("INVAR_A11Y", "1");
        h.ctx.manager = null;
        check(A11y.computeScreenReaderOn(h.ctx), "INVAR_A11Y=1 keeps computeScreenReaderOn true when am is null");
        h.reset();
        h.a11y.dispatchContentChanged();
        h.a11y.send(1, AccessibilityEvent.TYPE_VIEW_CLICKED);
        check(AccessibilityEvent.obtainedCount == 0, "no event obtained when am is null");
        check(h.sent.isEmpty(), "no event dispatched when am is null");

        // 2. INVAR_A11Y=1 with disabled AccessibilityManager: tree stays readable, dispatch is suppressed.
        h.ctx.manager = new AccessibilityManager(false);
        check(A11y.computeScreenReaderOn(h.ctx), "INVAR_A11Y=1 keeps computeScreenReaderOn true when am is disabled");
        h.reset();
        h.a11y.dispatchContentChanged();
        h.a11y.send(1, AccessibilityEvent.TYPE_VIEW_CLICKED);
        check(AccessibilityEvent.obtainedCount == 0, "no event obtained when am is disabled");
        check(h.sent.isEmpty(), "no event dispatched when am is disabled");

        // 3. Enabled AccessibilityManager: both dispatchContentChanged and send deliver events normally.
        h.ctx.manager = new AccessibilityManager(true);
        h.reset();
        h.a11y.set("T\u001f1\u001f0\nN\u001f1\u001fButton\u001f\u001f0\u001f0\u001f100\u001f40\u001fPlay\u001f\u001f\u001f\u001f\u001f\u001fa\u001f1\u001f");
        check(AccessibilityEvent.obtainedCount == 1, "dispatchContentChanged obtains 1 event when enabled");
        check(h.sent.size() == 1, "dispatchContentChanged delivers 1 event when enabled");
        AccessibilityEvent contentEv = h.sent.get(0);
        check(contentEv.eventType == AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED, "content event type");
        check(contentEv.contentChangeTypes == AccessibilityEvent.CONTENT_CHANGE_TYPE_SUBTREE, "content change type");
        check(contentEv.sourceView == h.view && contentEv.sourceVirtualId == -1, "content event source");
        check("dev.invar.test".contentEquals(contentEv.packageName), "content event package");

        h.reset();
        h.a11y.send(1, AccessibilityEvent.TYPE_VIEW_CLICKED);
        check(AccessibilityEvent.obtainedCount == 1, "send obtains 1 event when enabled");
        check(h.sent.size() == 1, "send delivers 1 event when enabled");
        AccessibilityEvent clickEv = h.sent.get(0);
        check(clickEv.eventType == AccessibilityEvent.TYPE_VIEW_CLICKED, "click event type");
        check(clickEv.sourceView == h.view && clickEv.sourceVirtualId == 1, "click event source");
        check("android.widget.Button".contentEquals(clickEv.className), "click event class");
        check(clickEv.getText().size() == 1 && "Play".contentEquals(clickEv.getText().get(0)), "click event text");

        // 4. Null parent: no event allocated even when AccessibilityManager is enabled.
        h.view.setParentForTest(null);
        h.reset();
        h.a11y.dispatchContentChanged();
        h.a11y.send(1, AccessibilityEvent.TYPE_VIEW_CLICKED);
        check(AccessibilityEvent.obtainedCount == 0, "no event obtained when parent is null");
        check(h.sent.isEmpty(), "no event dispatched when parent is null");

        // 5. INVAR_A11Y unset with disabled AccessibilityManager: computeScreenReaderOn is false and no crash.
        h.view.setParentForTest(h.parent);
        Env.values.remove("INVAR_A11Y");
        h.ctx.manager = new AccessibilityManager(false);
        check(!A11y.computeScreenReaderOn(h.ctx), "computeScreenReaderOn is false when env unset and am disabled");
        h.reset();
        h.a11y.dispatchContentChanged();
        h.a11y.send(1, AccessibilityEvent.TYPE_VIEW_CLICKED);
        check(AccessibilityEvent.obtainedCount == 0, "no event obtained when env unset and am disabled");
        check(h.sent.isEmpty(), "no event dispatched when env unset and am disabled");

        System.out.println("A11yDispatchTest: ok");
    }
}

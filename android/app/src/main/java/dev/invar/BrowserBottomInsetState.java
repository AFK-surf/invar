package dev.invar;

import java.util.Locale;

/**
 * Per-browser dynamic bottom scroll inset state machine for Android WebView.
 * Pure JDK so unit tests can exercise normalization, deduplication, pre-creation buffering,
 * navigation re-application, scale updates, and post-close suppression without an Android runtime.
 */
final class BrowserBottomInsetState {
    interface Sink {
        void evalJs(String script);
    }

    private boolean closed;
    private boolean webReady;
    private double bottomInsetDp;
    private float scale = 1.0f;
    private double appliedCssPx = -1.0;

    static double normalize(double raw) {
        return (Double.isFinite(raw) && raw > 0.0) ? raw : 0.0;
    }

    static double dpToCssPx(double dp, float scale) {
        double d = normalize(dp);
        if (d <= 0.0) return 0.0;
        double s = scale > 0f ? (double) scale : 1.0;
        return d / s;
    }

    /**
     * Builds an idempotent, CSP-safe Constructable Stylesheet script that:
     * 1. Re-attaches our sheet if the page overwrote {@code document.adoptedStyleSheets}.
     * 2. Uses static flow {@code html::after} first; if the layout constrains root height
     *    (e.g. {@code html,body{height:100%}}, flex column, floats, absolute root, {@code html{display:flex}},
     *    or page-owned {@code html::after}) so {@code scrollingElement.scrollHeight} does not grow by {@code p},
     *    falls back to an absolutely positioned one placed at the measured content end ({@code html::before} where
     *    {@code html::after} is the page's own).
     * 3. Observes size, DOM, and scroll changes while {@code p > 0} so dynamic content growth and
     *    {@code adoptedStyleSheets} replacements stay synchronized, and disconnects everything cleanly at {@code p <= 0}.
     *    A root that does not grow with its content does not change size either: the boxes its content is in are
     *    observed then.
     * 4. Leaves a root at its top that no finger can scroll ({@code overflow:hidden|clip}, an app shell) as it is:
     *    given room, a script's {@code scrollIntoView} would shift the whole page with no way back.
     */
    static String buildScript(double cssPx) {
        double p = normalize(cssPx);
        String px = (p <= 0.0) ? "0" : String.format(Locale.ROOT, "%.3f", p);
        return "(function(p){try{"
                + "var d=document,w=window,e=d.scrollingElement||d.documentElement,k='__invarBottomInsetSheet';"
                + "if(typeof CSSStyleSheet!=='function'||!d.adoptedStyleSheets||!e)return;"
                + "var s=d[k];"
                + "var cleanup=function(st){"
                + "if(!st)return;"
                + "if(st.raf){w.cancelAnimationFrame(st.raf);st.raf=0;}"
                + "if(st.ro){st.ro.disconnect();st.ro=null;}"
                + "if(st.mo){st.mo.disconnect();st.mo=null;}"
                + "if(st.ma){st.ma.disconnect();st.ma=null;}"
                + "if(st.onScroll){w.removeEventListener('scroll',st.onScroll);st.onScroll=null;}"
                + "if(st.sheet&&d.adoptedStyleSheets){"
                + "d.adoptedStyleSheets=d.adoptedStyleSheets.filter(function(x){return x!==st.sheet;});}"
                + "delete d[k];};"
                + "if(p<=0){cleanup(s);return;}"
                + "if(!s){s={sheet:new CSSStyleSheet(),p:0,mode:'flow',end:0,busy:false,raf:0,ro:null,bodyRo:false,kids:[],mo:null,ma:null,onScroll:null};d[k]=s;}"
                + "var put=function(css){"
                + "if(d.adoptedStyleSheets.indexOf(s.sheet)<0){d.adoptedStyleSheets=d.adoptedStyleSheets.concat([s.sheet]);}"
                + "s.sheet.replaceSync(css);};"
                + "var still=function(el){"
                + "if(el.scrollTop>0)return false;"
                + "var v=w.getComputedStyle(d.documentElement).overflowY;"
                + "if(v==='visible'&&d.body)v=w.getComputedStyle(d.body).overflowY;"
                + "return v==='hidden'||v==='clip';};"
                + "var owned=function(n){var c=w.getComputedStyle(d.documentElement,n).content;return !!c&&c!=='none'&&c!=='normal';};"
                + "var watch=function(){"
                + "if(!s.ro)return;"
                + "var ks=[],q=s.mode==='abs'&&d.body?[d.body]:[];"
                + "while(q.length&&ks.length<64){"
                + "var c=q.shift().children;"
                + "for(var i=c.length-1;i>=0&&ks.length<64;i--){"
                + "ks.push(c[i]);"
                + "if(c[i].scrollHeight>c[i].clientHeight+1&&w.getComputedStyle(c[i]).overflowY==='visible')q.push(c[i]);}}"
                + "s.kids.forEach(function(x){if(ks.indexOf(x)<0)s.ro.unobserve(x);});"
                + "ks.forEach(function(x){if(s.kids.indexOf(x)<0)s.ro.observe(x);});"
                + "s.kids=ks;};"
                + "s.p=p;"
                + "s.fit=function(){"
                + "if(s.busy)return;s.busy=true;"
                + "try{"
                + "var el=d.scrollingElement||d.documentElement;if(!el)return;"
                + "if(s.p<=0){cleanup(s);return;}"
                + "if(still(el)){"
                + "if(s.mode!=='none'||d.adoptedStyleSheets.indexOf(s.sheet)<0){put('');s.mode='none';s.end=0;watch();}"
                + "return;}"
                + "var sy=el.scrollTop;"
                + "put('');"
                + "var own=owned('::after')&&!owned('::before');"
                + "var end=el.scrollHeight;"
                + "if(!own)put('html::after{content:\"\"!important;display:block!important;position:static!important;float:none!important;clear:both!important;height:'+s.p+'px!important;pointer-events:none!important;}');"
                + "s.mode='flow';"
                + "if(own||el.scrollHeight<end+s.p-1){"
                + "s.mode='abs';"
                + "put('html::'+(own?'before':'after')+'{content:\"\"!important;display:block!important;position:absolute!important;left:0!important;right:auto!important;bottom:auto!important;margin:0!important;width:1px!important;top:'+end+'px!important;height:'+s.p+'px!important;pointer-events:none!important;}');"
                + "}"
                + "s.end=end;"
                + "watch();"
                + "if(sy>0&&Math.abs(el.scrollTop-sy)>0.5)el.scrollTo({top:sy,left:el.scrollLeft,behavior:'instant'});"
                + "}finally{s.busy=false;}};"
                + "var sched=function(){if(s.raf||s.p<=0)return;s.raf=w.requestAnimationFrame(function(){s.raf=0;s.fit();});};"
                + "s.fit();"
                + "if(!s.ro&&typeof ResizeObserver==='function'){"
                + "s.ro=new ResizeObserver(function(){if(s.p>0&&!s.busy)sched();});"
                + "if(d.documentElement)s.ro.observe(d.documentElement);}"
                + "if(s.ro&&!s.bodyRo&&d.body){s.ro.observe(d.body);s.bodyRo=true;}"
                + "watch();"
                + "if(!s.mo&&typeof MutationObserver==='function'){"
                + "s.mo=new MutationObserver(function(){"
                + "if(s.p>0&&!s.busy&&(s.mode==='abs'||d.adoptedStyleSheets.indexOf(s.sheet)<0))sched();});"
                + "var root=d.body||d.documentElement;"
                + "if(root)s.mo.observe(root,{childList:true,subtree:true});"
                + "s.ma=new MutationObserver(function(){"
                + "var el=d.scrollingElement||d.documentElement;"
                + "if(s.p>0&&!s.busy&&el&&still(el)!==(s.mode==='none'))sched();});}"
                + "if(s.ma)[d.documentElement,d.body].forEach(function(x){if(x)s.ma.observe(x,{attributes:true,attributeFilter:['class','style']});});"
                + "if(!s.onScroll){"
                + "s.onScroll=function(){"
                + "if(s.p<=0||s.busy)return;"
                + "var el=d.scrollingElement||d.documentElement;"
                + "if(d.adoptedStyleSheets.indexOf(s.sheet)<0||s.mode==='none'||(s.mode==='abs'&&el&&Math.abs(el.scrollHeight-(s.end+s.p))>1))sched();};"
                + "w.addEventListener('scroll',s.onScroll,{passive:true});}"
                + "}catch(e){}})(" + px + ");";
    }

    double currentDp() {
        return bottomInsetDp;
    }

    void onWebReady() {
        if (closed) return;
        webReady = true;
    }

    void onPageStarted() {
        if (closed) return;
        appliedCssPx = -1.0;
    }

    void onPageReady(Sink sink) {
        if (closed || !webReady) return;
        double target = dpToCssPx(bottomInsetDp, scale);
        if (target <= 0.0 && appliedCssPx <= 0.0) {
            appliedCssPx = 0.0;
            return;
        }
        appliedCssPx = target;
        sink.evalJs(buildScript(target));
    }

    void setBottomInset(double raw, Sink sink) {
        if (closed) return;
        double next = normalize(raw);
        if (Math.abs(next - bottomInsetDp) < 1e-6) {
            return;
        }
        bottomInsetDp = next;
        if (!webReady) return;
        double target = dpToCssPx(bottomInsetDp, scale);
        if (appliedCssPx >= 0.0 && Math.abs(appliedCssPx - target) < 1e-4) {
            return;
        }
        appliedCssPx = target;
        sink.evalJs(buildScript(target));
    }

    void setScale(float nextScale, Sink sink) {
        if (closed || !(nextScale > 0f)) return;
        if (Math.abs(nextScale - scale) < 1e-6f) return;
        scale = nextScale;
        if (!webReady || (bottomInsetDp <= 0.0 && appliedCssPx <= 0.0)) return;
        double target = dpToCssPx(bottomInsetDp, scale);
        if (appliedCssPx >= 0.0 && Math.abs(appliedCssPx - target) < 1e-4) {
            return;
        }
        appliedCssPx = target;
        sink.evalJs(buildScript(target));
    }

    void close() {
        closed = true;
        webReady = false;
    }
}

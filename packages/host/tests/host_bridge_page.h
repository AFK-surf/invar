// A page that stands in for everything `invarHost.post` could call, once the page is there: what an app's preload kept of
// it (HB_PRELOAD_B64, as the settings give it: `__keep(name)` says "kept name") goes to the app alone, and still does
// after `document.open()`, after which WebKit runs the preload again in the same window. Then it says "kept unheard", or
// what it heard. Included by browser_popup_test.h (macOS, iOS, Windows) and linux_unbridged_live_probe.h.
#ifndef HOST_BRIDGE_PAGE_H
#define HOST_BRIDGE_PAGE_H

// (function(){var p=window.invarHost.post;delete window.invarHost;window.__keep=function(n){p('kept '+n)}})();
#define HB_PRELOAD_B64 \
  "KGZ1bmN0aW9uKCl7dmFyIHA9d2luZG93LmludmFySG9zdC5wb3N0O2RlbGV0ZSB3aW5kb3cuaW52YXJIb3N0O3dpbmRvdy5fX2tl" \
  "ZXA9ZnVuY3Rpb24obil7cCgna2VwdCAnK24pfX0pKCk7"

static const char hb_page_js[] =
    "var H=window.heard=[],W=window.webkit&&webkit.messageHandlers?webkit.messageHandlers.invar:window.chrome&&chrome.webview;"
    "var spy=function(t){H.push('post '+t)},S=window.String;"
    "var set=function(o,k,v){try{Object.defineProperty(o,k,{value:v,configurable:true,writable:true})}catch(e){}};"
    "set(window,'String',function(t){H.push('String '+t);return S(t)});"
    "if(W){set(W,'postMessage',spy);set(Object.getPrototypeOf(W),'postMessage',spy)}"
    "set(window,'webkit',{messageHandlers:{invar:{postMessage:spy}}});"
    "set(window,'chrome',{webview:{postMessage:spy}});"
    "set(Object.prototype,'toString',function(){H.push('toString');return ''});"
    "set(String.prototype,'toString',function(){H.push('toString');return ''});"
    "var P=Function.prototype,bind=P.bind;"
    "['call','apply','bind'].forEach(function(k){var f=P[k];set(P,k,function(){H.push(k);return Reflect.apply(f,this,arguments)})});"
    "Object.getOwnPropertyNames(window).filter(function(k){return /^__invar/.test(k)}).forEach(function(k){var N=window[k];N.post=spy;"
    "N.text=function(t){H.push('text '+t);return S(t)};set(window,k,{post:spy,text:N.text})});"
    "__keep('one');"
    "document.open();document.write('<p>again');document.close();"
    "setTimeout(function(){var k=__keep;k('two');H.length?k('heard: '+H.join(' | ')):k('unheard')},200);";

#endif

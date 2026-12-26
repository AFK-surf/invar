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

// window.__app='s3cret';
// if(location.pathname!='/waiting')invarHost.post('start '+JSON.stringify({v:window.__app})+' '+location.pathname);
// addEventListener('pageshow',e=>invarHost.post('show '+location.pathname+' '+e.persisted));
#define HB_ISOLATED_B64 \
  "d2luZG93Ll9fYXBwPSdzM2NyZXQnO2lmKGxvY2F0aW9uLnBhdGhuYW1lIT0nL3dhaXRpbmcnKWludmFySG9zdC5wb3N0KCdzdGFydCAn" \
  "K0pTT04uc3RyaW5naWZ5KHt2OndpbmRvdy5fX2FwcH0pKycgJytsb2NhdGlvbi5wYXRobmFtZSk7YWRkRXZlbnRMaXN0ZW5lcigncGFn" \
  "ZXNob3cnLGU9PmludmFySG9zdC5wb3N0KCdzaG93ICcrbG9jYXRpb24ucGF0aG5hbWUrJyAnK2UucGVyc2lzdGVkKSk7"

// A page can inspect its own globals and write the DOM, never the isolated world's globals or binding.
#define HB_ISOLATED_PAGE \
  "<script>document.body.dataset.seen=[typeof window.invarHost,typeof window.__app," \
  "typeof window.__invarIsoPost,typeof (window.webkit&&webkit.messageHandlers&&webkit.messageHandlers.invarIso)].join('|');" \
  "window.__app='page';Object.prototype.isoValue='page';</script>"

// window.__app='s3cret';
// addEventListener('pagehide',()=>invarHost.post('bye '+location.hostname+location.pathname));
// addEventListener('pageshow',e=>invarHost.post('show '+location.hostname+location.pathname+' '+e.persisted));
#define HB_ISOLATED_PAGEHIDE_B64 \
  "d2luZG93Ll9fYXBwPSdzM2NyZXQnO2FkZEV2ZW50TGlzdGVuZXIoJ3BhZ2VoaWRlJywoKT0+aW52YXJIb3N0LnBvc3QoJ2J5ZSAnK2xv" \
  "Y2F0aW9uLmhvc3RuYW1lK2xvY2F0aW9uLnBhdGhuYW1lKSk7YWRkRXZlbnRMaXN0ZW5lcigncGFnZXNob3cnLGU9PmludmFySG9zdC5w" \
  "b3N0KCdzaG93ICcrbG9jYXRpb24uaG9zdG5hbWUrbG9jYXRpb24ucGF0aG5hbWUrJyAnK2UucGVyc2lzdGVkKSk7"

// window.__isoOnly='ok';
#define HB_ISOLATED_ONLY_B64 "d2luZG93Ll9faXNvT25seT0nb2snOw=="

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

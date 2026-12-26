#pragma once

// A page's way to the app (`invarHost.post(text)`), run at document start before any other script in the window: one
// script on WebKit (WKWebView, WebKitGTK), two on Windows (WebView2: MB_HOST_BRIDGE_WEBVIEW2_JS below, and a popup's);
// Android's is in NativeViews.java, the web's in host.js (PAGE_BRIDGE). Each is strict: whatever of a page's runs as a
// word goes finds neither its caller nor the word (`caller`, `arguments`, `Error.prepareStackTrace`'s call sites).

// WebKit's. HANDLER is the engine's own object to post to,
// KEY a name made at random for each view (letters, digits, `-`), PREFIX what goes before each word (Linux's token, ""
// elsewhere).
//
// What it calls (`String`, the handler's `postMessage`) is taken here, before a script of this window's page: what that
// page puts in their place afterwards is not called by a `post` an app's preload kept. WebKit runs a page's scripts again
// in the same window after `document.open()`, with the page's own changes in it: what was taken the first time is used
// then too. It is kept under KEY, where no script can write over it once it is there. The name is made at random so that
// a page cannot put something of its own there before its view's first script has run; it is no secret after that: one
// name serves every frame of a view, and any page in it can list it (`Object.getOwnPropertyNames`). What is kept gives a
// page no more than it has: the handler itself, never PREFIX.
//
// What it cannot hold off (WebKit): a window another page of the same site had first, a popup opened, or a frame made, at
// an address of its opener's or parent's own site. WebKit gives that page the window before any script has run in it, a
// host's in whatever world among them, and keeps the window for the document that loads: it may have put its own function
// for the handler's `postMessage` (or its prototype's), or for a builtin such as `JSON.stringify`, or something of its own
// under KEY, and the engine's own is then nowhere to be taken from (`window.webkit` itself cannot be redefined). A world of
// the host's own cannot protect a bridge in the page world. Keep both the preload and its bridge in the isolated
// world when they must be private. A popup's page-world preload
// should hold no secret (`PopupSpec`'s `preload`), and one with a secret should say nothing in a frame: ask
// `top !== window`, which no script can redefine, not by way of `globalThis` or `self`, which any can.
#define MB_HOST_BRIDGE_JS(HANDLER, KEY, PREFIX)                                                                        \
  "(function(w,q,k){'use strict';"                                                                                     \
  "var n=w[q];"                                                                                                        \
  "if(!n){var h=" HANDLER ";n=Object.freeze({post:h.postMessage.bind(h),text:String});"                                \
  "Object.defineProperty(w,q,{value:n})}"                                                                              \
  "var s=n.post,S=n.text;"                                                                                             \
  "w.invarHost={post:function(t){s(k+(typeof t==='string'?t:S(t)))}}"                                                  \
  "})(window,'__invar" KEY "','" PREFIX "');"
// WebKit's isolated main-frame bridge: tags each document with a fresh id and bfcache sequence,
// sends an internal handshake ('H') at document start and on persisted pageshow, and marks posts
// sent during/after pagehide ('P') separately from active posts ('A') so an outgoing document can
// deliver its final messages without releasing work queued for a pending navigation.
#define MB_HOST_BRIDGE_ISO_JS(HANDLER, KEY, PREFIX)                                                                    \
  "(function(w,q,k){'use strict';"                                                                                     \
  "var n=w[q];"                                                                                                        \
  "if(!n){var h=" HANDLER ";n=Object.freeze({post:h.postMessage.bind(h),text:String,add:w.addEventListener.bind(w)});" \
  "Object.defineProperty(w,q,{value:n})}"                                                                              \
  "var s=n.post,S=n.text,a=n.add,id='',seq=0,alive=1,i=0;"                                                             \
  "for(;i<16;i++)id+=((Math.random()*16)|0).toString(16);"                                                             \
  "s(k+'H'+id+':0:');"                                                                                                 \
  "a('pagehide',function(){alive=0},true);"                                                                            \
  "a('pageshow',function(e){alive=1;if(e&&e.persisted){seq++;s(k+'H'+id+':'+seq+':')}},true);"                         \
  "w.invarHost={post:function(t){s(k+(alive?'A':'P')+id+':'+seq+':'+(typeof t==='string'?t:S(t)))}}"                   \
  "})(window,'__invar" KEY "','" PREFIX "');"
#define MB_HOST_BRIDGE_WEBKIT "window.webkit.messageHandlers.invar"
#define MB_HOST_BRIDGE_WEBKIT_ISO "window.webkit.messageHandlers.invarIso"

// WebView2's, of every view but a popup: what it calls is taken here, before a script of the page's, and nothing the page
// puts in its place afterwards is asked for or given a word. At `about:blank` too: a page its own opened can send it there
// and change that document. (`chrome.webview` not there yet as this runs: asked for as each word goes.)
#define MB_HOST_BRIDGE_WEBVIEW2_JS                                                                                     \
  "(function(w){'use strict';"                                                                                         \
  "var S=String,h=w.chrome&&w.chrome.webview,p=h&&h.postMessage.bind(h);"                                              \
  "w.invarHost={post:function(t){"                                                                                     \
  "t=typeof t==='string'?t:S(t);"                                                                                      \
  "if(p)p(t);else w.chrome.webview.postMessage(t)}}"                                                                   \
  "})(window);"

// WebView2's, of a popup's view: its host knows it for one, a script cannot tell. It runs once for each window, and a
// popup's window is there before its page: an empty document's (`about:blank`), kept by the page that loads where that is
// of its opener's own site, this script not run again. WebView2 loses what is posted by a `chrome.webview` first asked for
// in a document that has gone since, no error said (MicrosoftEdge/WebView2Feedback#5837). So in an empty document it is
// asked for only as a word goes; elsewhere it is taken at once, as above. A word said in the empty document all the same
// (by a preload as it starts) is heard, and may be the last of that window's: a popup's preload should say nothing before
// it is called on.
//
// A window that was an empty document's holds nothing off: whatever is put in the place of `chrome.webview`, at any time,
// by its opener or by its own page, is given every word said from then on (the script being strict keeps a word only from
// who looks for it up the callers). Never give a popup a preload with a secret.
#define MB_HOST_BRIDGE_WEBVIEW2_POPUP_JS                                                                               \
  "(function(w){'use strict';"                                                                                         \
  "var S=String,h,p;"                                                                                                  \
  "if(w.location.href.slice(0,11)!=='about:blank'&&(h=w.chrome&&w.chrome.webview))p=h.postMessage.bind(h);"            \
  "w.invarHost={post:function(t){"                                                                                     \
  "t=typeof t==='string'?t:S(t);"                                                                                      \
  "if(p)p(t);else w.chrome.webview.postMessage(t)}}"                                                                   \
  "})(window);"

#pragma once

// Shared document-start JS hook injected into Apple (WKWebView), Windows (WebView2), and Linux (WebKitGTK) web views.
// Installed as `(MB_WEB_AUDIO_HOOK_JS)("token");` with a per-view random token gating `window.__invarAudio` (while
// native page mute enforces hard silence at the browser engine level). Original WebAudio and HTMLMediaElement methods
// stay in private closures, and per-AudioContext suspend/resume transitions are serialized on a promise chain so rapid
// hide -> show -> hide sequences never leave a context running while hidden or stuck suspended on show.
// A resume the engine holds back till a person's tap answers nothing till then: it holds up neither a resume asked
// after it (the tap's own, called at once: what starts it is being called in the tap) nor, 2 s on, a suspend (Z: how many
// suspends of a context are asked and not done; `hold`).
// `apply`'s modes: suspend, resume, close, and "unheard": shown again, but with nobody having tapped a page that must be
// tapped to sound (NativeView::page's `media_needs_tap`): what the host runs counts as a tap in WebKit, so nothing with
// sound that was asked for while away is started here, only what is muted.
#define MB_WEB_AUDIO_HOOK_JS                                                                                         \
  "(function(T){"                                                                                                    \
  "var S=false,C=false,L=new Set(),ML=new Set(),H=new WeakSet(),R=new WeakSet(),M=new WeakSet(),MS=new WeakSet(),"   \
  "Q=new WeakMap(),Z=new WeakMap(),acOrig=new WeakMap(),seen=new Map(),W=typeof WeakRef==='function';"               \
  "var dQsa=typeof Document==='function'&&Document.prototype&&Document.prototype.querySelectorAll;"                  \
  "var fWinDesc=typeof HTMLIFrameElement==='function'&&HTMLIFrameElement.prototype&&"                                \
  "Object.getOwnPropertyDescriptor(HTMLIFrameElement.prototype,'contentWindow');"                                    \
  "var fWinGet=fWinDesc&&fWinDesc.get;"                                                                              \
  "function each(set,fn,ac){set.forEach(function(e){var o=W?e.deref():e;"                                            \
  "if(!o||(ac&&o.state==='closed')){set.delete(e);return;}fn(o);});}"                                                \
  "function enqueue(c,fn){var prev=Q.get(c),next;"                                                                   \
  "var p=prev?prev.then(fn,fn):Promise.resolve().then(fn);"                                                          \
  "next=p.then(function(v){if(Q.get(c)===next)Q.delete(c);return v;},"                                               \
  "function(e){if(Q.get(c)===next)Q.delete(c);throw e;});"                                                           \
  "var guard=next.then(function(){},function(){});"                                                                  \
  "Q.set(c,guard);guard.then(function(){if(Q.get(c)===guard)Q.delete(c);});"                                         \
  "return next;}"                                                                                                    \
  "function hold(p){return Promise.race([p,new Promise(function(y){setTimeout(y,2000);})]);}"                        \
  "function away(c,p){Z.set(c,(Z.get(c)||0)+1);var d=function(){Z.set(c,Z.get(c)-1);};p.then(d,d);return p;}"        \
  "function findOrig(c){for(var p=Object.getPrototypeOf(c);p;p=Object.getPrototypeOf(p)){"                           \
  "var o=acOrig.get(p);if(o)return o;}return null;}"                                                                 \
  "function rawSus(c){var o=findOrig(c);return o&&o.sus||null;}"                                                     \
  "function rawRes(c){var o=findOrig(c);return o&&o.res||null;}"                                                     \
  "function wrap(k){var O=window[k];if(!O)return;"                                                                   \
  "if(seen.has(O)){try{window[k]=seen.get(O);}catch(_){}return;}"                                                    \
  "var p=O.prototype,oRes=p&&p.resume,oSus=p&&p.suspend;"                                                            \
  "if(p&&!acOrig.has(p)){"                                                                                           \
  "acOrig.set(p,{res:oRes,sus:oSus});"                                                                               \
  "if(oRes){p.resume=function(){"                                                                                    \
  "if(C)return Promise.resolve();"                                                                                   \
  "if(S){H.add(this);return Promise.resolve();}"                                                                     \
  "var self=this,args=arguments;R.add(self);"                                                                        \
  "var run=function(){"                                                                                              \
  "if(C){R.delete(self);return Promise.resolve();}"                                                                  \
  "if(S){H.add(self);R.delete(self);return Promise.resolve();}"                                                      \
  "var pr=oRes.apply(self,args);"                                                                                    \
  "if(pr&&typeof pr.then==='function')return pr.then(function(v){R.delete(self);return v;},"                         \
  "function(e){R.delete(self);throw e;});"                                                                           \
  "R.delete(self);return pr;};"                                                                                      \
  "if(!Q.has(self)){var out=run();"                                                                                  \
  "if(out&&typeof out.then==='function'){var tail;"                                                                  \
  "var fin=function(){if(Q.get(self)===tail)Q.delete(self);};"                                                       \
  "tail=hold(out).then(fin,fin);Q.set(self,tail);}"                                                                  \
  "return out;}"                                                                                                     \
  "return Z.get(self)?enqueue(self,run):run();};}"                                                                   \
  "if(oSus){p.suspend=function(){"                                                                                   \
  "var self=this,args=arguments;H.delete(self);R.delete(self);"                                                      \
  "if(!Q.has(self)){var out=oSus.apply(self,args);"                                                                  \
  "if(out&&typeof out.then==='function'){var tail;"                                                                  \
  "var fin=function(){if(Q.get(self)===tail)Q.delete(self);};"                                                       \
  "tail=out.then(fin,fin);Q.set(self,tail);away(self,out);}"                                                         \
  "return out;}"                                                                                                     \
  "return away(self,enqueue(self,function(){return oSus.apply(self,args);}));};}}"                                   \
  "var P=typeof Proxy==='function'?new Proxy(O,{construct:function(T0,a,n){"                                         \
  "var c=Reflect.construct(T0,a,n);L.add(W?new WeakRef(c):c);"                                                       \
  "if(C){try{c.close();}catch(_){}}"                                                                                 \
  "else if(S){H.add(c);away(c,enqueue(c,function(){if(S&&!C&&c.state!=='closed'){"                                   \
  "try{var fn=rawSus(c);if(fn)return fn.call(c);}catch(_){}}}));}"                                                   \
  "return c;}}):O;"                                                                                                  \
  "seen.set(O,P);try{window[k]=P;}catch(_){}}"                                                                       \
  "wrap('AudioContext');wrap('webkitAudioContext');"                                                                 \
  "var mp=typeof HTMLMediaElement==='function'&&HTMLMediaElement.prototype,oPlay=mp&&mp.play,oPause=mp&&mp.pause;"   \
  "if(oPlay){mp.play=function(){"                                                                                    \
  "if(!MS.has(this)){MS.add(this);ML.add(W?new WeakRef(this):this);}"                                                \
  "if(C){try{if(oPause)oPause.call(this);this.muted=true;}catch(_){}return Promise.resolve();}"                      \
  "if(S){M.add(this);return Promise.resolve();}"                                                                     \
  "return oPlay.apply(this,arguments);};}"                                                                           \
  "if(oPause){mp.pause=function(){M.delete(this);return oPause.apply(this,arguments);};}"                            \
  "function qsa(sel){try{return dQsa?dQsa.call(document,sel):document.querySelectorAll(sel);}catch(_){return[];}}"   \
  "function allMedia(fn){var done=new Set(),v=function(m){if(!m||done.has(m))return;done.add(m);fn(m);};"            \
  "try{var ns=qsa('audio,video');for(var i=0;i<ns.length;i++)v(ns[i]);}catch(_){}each(ML,v,false);}"                 \
  "function apply(mode,tok){"                                                                                        \
  "if(tok!==T)return;"                                                                                               \
  "if(mode==='close'){C=true;S=true;each(L,function(c){H.delete(c);R.delete(c);try{c.close();}catch(_){}},true);"    \
  "allMedia(function(m){try{(oPause||m.pause).call(m);m.muted=true;}catch(_){}});}"                                  \
  "else if(mode==='suspend'){var wasS=S;S=true;each(L,function(c){"                                                  \
  "if(wasS&&H.has(c)&&(Z.get(c)||(c.state!=='running'&&!R.has(c))))return;"                                          \
  "if(c.state==='running'||R.has(c)||H.has(c)){"                                                                     \
  "H.add(c);away(c,enqueue(c,function(){if(S&&!C&&c.state!=='closed'){"                                              \
  "try{var fn=rawSus(c);if(fn)return fn.call(c);}catch(_){}}}));}},true);"                                           \
  "allMedia(function(m){if(!m.paused){M.add(m);try{(oPause||m.pause).call(m);}catch(_){}}});}"                       \
  "else if(mode==='resume'||mode==='unheard'){if(C)return;S=false;var U=mode==='unheard';"                           \
  "each(L,function(c){if(H.has(c)&&U){H.delete(c);R.delete(c);}else if(H.has(c)){"                                   \
  "H.delete(c);R.add(c);enqueue(c,function(){if(S||C||c.state==='closed'){R.delete(c);return;}"                      \
  "try{var fn=rawRes(c);if(fn){var pr=fn.call(c);"                                                                   \
  "if(pr&&typeof pr.then==='function')return hold(pr.then(function(){R.delete(c);},function(){R.delete(c);}));}}"    \
  "catch(_){}R.delete(c);});}},true);"                                                                               \
  "allMedia(function(m){if(M.has(m)){M.delete(m);if(U&&!m.muted)return;try{var r=(oPlay||m.play).call(m);"           \
  "if(r&&r.catch)r.catch(function(){});}catch(_){}}});}"                                                             \
  "if(fWinGet){var ifs=qsa('iframe');for(var i=0;i<ifs.length;i++){try{var cw=fWinGet.call(ifs[i]);"                 \
  "if(cw&&cw.__invarAudio)cw.__invarAudio(mode,tok);}catch(_){}}}}"                                                  \
  "Object.defineProperty(window,'__invarAudio',{value:apply,configurable:false,writable:false,enumerable:false});"   \
  "})"

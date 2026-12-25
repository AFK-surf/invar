// A page that tries to sound by itself every way a page can, and again as it is tapped, for the hosts' tests of
// NativeView::page's `media_needs_tap` (apple_views_test.m, win_views_cookie_test.cpp, linux_unbridged_live_probe.h):
// an <audio> and a <video> with sound (autoplay, and play()), and Web Audio, each as good as silent; a muted <video>
// beside them. How each went is what the page itself was told (play()'s refusal, `playing`, the context's state), kept in
// `n` as the bits below, never a wait of so long. It is all one button. Each time `n` changes the page says it to its
// host, where it has one ("tap <n>"). A <video> begun and paused again before any press is held back too, the way
// WebKitGTK does it now and then (linux_unbridged_live_probe.h live_page_tap): both its bits are set then.
#ifndef MEDIA_TAP_PAGE_H
#define MEDIA_TAP_PAGE_H
enum {
  TAP_AUDIO_REFUSED = 1,
  TAP_VIDEO_REFUSED = 2,
  TAP_AUDIO_SOUNDS = 4,
  TAP_VIDEO_SOUNDS = 8,
  TAP_WEB_AUDIO_RUNS = 16,
  TAP_MUTED_PLAYS = 32,
  TAP_EARLY = 64,  // one of the three sounded before the page was first pressed
  TAP_PRESSED = 128,
  TAP_REFUSED = TAP_AUDIO_REFUSED | TAP_VIDEO_REFUSED,
  TAP_SOUNDS = TAP_AUDIO_SOUNDS | TAP_VIDEO_SOUNDS | TAP_WEB_AUDIO_RUNS,
};
#define MEDIA_TAP_PAGE                                                                                                \
  "<!doctype html><title>tap</title><style>*{margin:0}button{position:fixed;inset:0;width:100%;height:100%}</style>"  \
  "<audio id=a autoplay loop></audio><video id=v autoplay loop></video><video id=m muted loop></video>"               \
  "<button id=b>tap</button><script>"                                                                                 \
  "let n=0;const le=(x,k)=>k?String.fromCharCode(x&255)+le(x>>8,k-1):'';"                                             \
  "const wav='data:audio/wav;base64,'+btoa('RIFF'+le(4036,4)+'WAVEfmt '+le(16,4)+le(1,2)+le(1,2)+le(8000,4)+"         \
  "le(8000,4)+le(1,2)+le(8,2)+'data'+le(4000,4)+'\\x80\\x81'.repeat(2000));"                                          \
  "const on=x=>{n|=x;if((x&28)&&!(n&128))n|=64;try{invarHost.post('tap '+n)}catch(e){}};"     \
  "const c=new AudioContext(),o=c.createOscillator(),g=c.createGain();g.gain.value=0;o.connect(g);"                   \
  "g.connect(c.destination);o.start();c.onstatechange=()=>{if(c.state=='running')on(16)};"                            \
  "const go=()=>{c.resume();for(const [e,no] of [[a,1],[v,2]])"                                                       \
  "e.play().catch(r=>{if(r.name=='NotAllowedError')on(no)})};"                                                        \
  "for(const [e,yes] of [[a,4],[v,8],[m,32]]){e.onplaying=()=>on(yes);e.src=wav}m.play();"                            \
  "v.onpause=()=>{if((n&136)==8)on(2)};"                                                                              \
  "addEventListener('pointerdown',()=>on(128),true);b.onclick=go;go()</script>"
#endif

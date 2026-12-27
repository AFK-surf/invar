# iOS's own Back goes back in the app

Three things of iOS's own ask an app to go back, with no gesture on the page: AssistiveTouch's Back (iOS 27.3: a tap of
its floating button can be set to it), VoiceOver's two-finger scrub, and Escape or Tab-B with Full Keyboard Access on.
An Invar app answered the scrub only on a dialog or sheet VoiceOver read, by closing it, and the others never. Now each
does what Back does on Android: while something in the app takes back (`View::takes_back`: a page of a `nav_stack`, a
sheet, a dialog, a menu), it goes back there; where nothing does, iOS is told there was nothing to go back from.

Nothing is to be changed in an app. What may be noticed:

- With VoiceOver on, a scrub on a page goes back a page: Apple asks it of what is "revealed modally or in a hierarchy".
  With Full Keyboard Access on, so does Escape.
- With VoiceOver or Switch Control on, a page with nothing to read (a picture alone, one still loading) that can be gone
  back from has one button to find, Back, in its top left corner.
- One tap goes back one level. On iOS a back within 300 ms of the last one, or while the page that one sent off is
  still sliding, is that one said again: it does nothing, and no handler of the app's is told, whatever has changed in
  between (a sheet opened in that time takes the next tap after it). That covers going back directly in the handler
  (including `Ctx::with_dismissed` and tree `Dismiss` actions) and in a synchronous `signals::effect` or `View::reacts`
  flushed at the end of the enclosing batch whose signal cause belongs to that tap (the enclosing message batch is never
  split or flushed early). Under `signals`'s last-write-wins cause tracking, if a later ordinary write in the same batch
  changes a dependency of a shared listener, that listener runs once on the committed state with the 300 ms double-tap
  window alone. An app that polls an old view's dismissal on a later frame (`action_asked` of `Dismiss`,
  `Overlay.dismissed`, `will_dismiss`), or defers going back to a later frame or timer, likewise has the 300 ms
  double-tap window alone (use an explicit callback or synchronous effect if the slide's full length must be held). A
  stack of the old views' (`Ctx::nav`) slides from when the first frame after the tap reaches the screen, so there it is
  the slide's length and 100 ms more: with that frame later than that, a tap in the slide's last moments goes back
  again. What the app does itself is as it was: its own back button goes back as often as it is pressed, and a page it
  sent off, or a finger did, holds up no back of iOS's. On other systems a back is a key's or a gesture's, and each
  still goes back.
- A back closes a menu of the system's (a button's, a bar item's) without the app being told, and iOS does not say of
  one closed with no row chosen what closed it. So a tap within 300 ms of that does nothing, also where a finger closed
  it by a tap beside it. A tap after those 300 ms goes back, and one after a row was chosen at once.
- A run's tape (`INVAR_DRAW_LOG=1`, `Tester::start_tape`) has every back the host hands to the app, one that then does
  nothing too. One the host keeps to itself, as with such a menu, is none of the app's input and is not on it. A tape
  does not say which system it was made on: play it again on a `Tester` of iOS (`platform=1`), as on any other each of
  its backs goes back.
- A back with no gesture that comes while a finger swipes the page (iOS's, a browser's Back, a mouse's back button)
  takes that page, from where the finger has it, and the rest of the swipe is told to nothing. Before, what takes back
  next was told it: with a stack of the old views' (`Ctx::nav`) back at its first page, what takes back around it
  (`Ctx::take_back`) went back as well when the finger lifted, and what follows back (`Ctx::follow_back`,
  `View::follows_back`) was told `LetGo` of a swipe that was over. (Nothing changes on Android, where a page of
  `ui::Nav` is swiped back by the system's own gesture.)
- XCUITest finds one more element in the app's window while VoiceOver and Switch Control are off: a point with no name
  in its corner, which AssistiveTouch looks for to have something to ask.
- What stands between a host and `ui` as `hostapi::set_back`'s callback `back(wid, kind, x, progress, edge)` may be told
  a fifth kind on iOS, 4: a back asked of a dialog that VoiceOver or Switch Control reads, where `edge` is its signed
  non-zero widget id (field 15, 0-based, of an `N` line in `hostapi::a11y_tree`, distinct from field 1's node id). It is
  delivered even when `back_enabled(false)` and is handed on as the others are. When no `set_back` callback is
  registered, it still comes as a `dismiss` on `hostapi::a11y_channel`. A legacy `Ctx::semantics` dialog must pass a
  non-zero `id` to receive `Dismiss`; one with `id=0` is consumed on iOS without triggering page back or delivering a
  callback or message.

`pop` and the like are as they were: each goes back as often as it is called, and says whether it did.

A stack that slides its pages by itself (neither `ui::Nav` nor `nav::nav_stack`) says when the page it sends off is
there, as it sends it off:

```pion
// (`end`: that moment, in the frames' clock, ui::clock_now)
ui::back_slides_till(end)
```

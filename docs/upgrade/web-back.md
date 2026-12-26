# The browser's Back goes back in the app

In a browser, Back (its button, a phone's back button or gesture) left the page however deep in the app its person was.
Now it does what Back does on Android: while something in the app takes back (`View::takes_back`: a page of a
`nav_stack`, a sheet, a dialog, a menu), it goes back there; where nothing does, it leaves the page as before.

Nothing is to be changed in an app. What may be noticed:

- While something takes back, one entry of the host's lies in the page's history, its address the page's. As with any
  entry a page puts on, the pages forward of it are dropped then.
- An app that keeps the history itself (`webpage::history_push`) is told its places on `history_channel` as before; Back
  goes between them.
- A page in a frame of another page is left as before.

A page with a router of its own beside the app, or one that leaves Back to the browser, says so before the app starts:

```html
<script>window.__invarBootConfig = { history: false };</script>
```

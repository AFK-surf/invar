#!/usr/bin/env node
// Web accessibility mirror (web/pion_host_bridge.mjs applyA11yTree) against a minimal fake DOM:
// two-letter state flags, one action per click/Enter on nested controls, DOM order following the
// semantic kids order, and descendants placed again when a parent moves.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

class FakeEvent {
  constructor(type, init = {}) {
    this.type = type;
    Object.assign(this, init);
    this.defaultPrevented = false;
    this.stopped = false;
  }
  preventDefault() { this.defaultPrevented = true; }
  stopPropagation() { this.stopped = true; }
}

class FakeText {
  constructor(data) {
    this.nodeType = 3;
    this.data = data;
    this.parentNode = null;
  }
  get textContent() { return this.data; }
}

class FakeElement {
  constructor(tag) {
    this.nodeType = 1;
    this.tagName = tag.toUpperCase();
    this.childNodes = [];
    this.parentNode = null;
    this.attrs = new Map();
    this.dataset = {};
    this.style = { cssText: "" };
    this.cssTextWrites = 0;
    let css = "";
    Object.defineProperty(this.style, "cssText", {
      enumerable: true,
      configurable: true,
      get: () => css,
      set: (v) => { css = String(v); this.cssTextWrites++; },
    });
    this.listeners = new Map();
    this.tabIndex = -1;
    this.disabled = false;
    this.id = "";
  }
  get isConnected() {
    let n = this;
    while (n.parentNode) n = n.parentNode;
    return n === doc.documentElement;
  }
  get children() { return this.childNodes.filter((c) => c.nodeType === 1); }
  get firstChild() { return this.childNodes[0] || null; }
  get textContent() { return this.childNodes.map((c) => c.textContent).join(""); }
  set textContent(v) {
    for (const c of this.childNodes) c.parentNode = null;
    this.childNodes = [];
    if (v) this.appendChild(new FakeText(String(v)));
  }
  setAttribute(k, v) { this.attrs.set(k, String(v)); }
  getAttribute(k) { return this.attrs.has(k) ? this.attrs.get(k) : null; }
  removeAttribute(k) { this.attrs.delete(k); }
  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(fn);
  }
  detach(child) {
    const i = this.childNodes.indexOf(child);
    if (i >= 0) this.childNodes.splice(i, 1);
    child.parentNode = null;
  }
  appendChild(child) { return this.insertBefore(child, null); }
  insertBefore(child, ref) {
    if (child.parentNode) {
      // (as a browser does: moved, even within its parent, it loses the focus, and what in it has it)
      if (child.contains(doc.activeElement)) doc.activeElement = doc.body;
      child.parentNode.detach(child);
    }
    const i = ref ? this.childNodes.indexOf(ref) : -1;
    if (i >= 0) this.childNodes.splice(i, 0, child);
    else this.childNodes.push(child);
    child.parentNode = this;
    return child;
  }
  removeChild(child) { this.detach(child); return child; }
  contains(other) {
    for (let n = other; n; n = n.parentNode) if (n === this) return true;
    return false;
  }
  focus() { doc.activeElement = this; }
  blur() { if (doc.activeElement === this) doc.activeElement = doc.body; }
  // bubbling dispatch, honouring stopPropagation
  dispatch(type, init) {
    const ev = new FakeEvent(type, { target: this, ...init });
    for (let n = this; n && !ev.stopped; n = n.parentNode) {
      for (const fn of n.listeners.get(type) || []) fn(ev);
    }
    return ev;
  }
}

const doc = {
  documentElement: new FakeElement("html"),
  body: null,
  activeElement: null,
  createElement: (tag) => new FakeElement(tag),
  createTextNode: (data) => new FakeText(data),
  getElementById(id) {
    const walk = (n) => {
      if (n.id === id) return n;
      for (const c of n.children) {
        const r = walk(c);
        if (r) return r;
      }
      return null;
    };
    return walk(doc.documentElement);
  },
};
doc.body = doc.documentElement.appendChild(new FakeElement("body"));
globalThis.document = doc;

const posted = [];
globalThis.__mbhost = { post: (ch, json) => posted.push([ch, JSON.parse(json)]) };

const rt = { getMemory: () => null, readUtf8: (s) => s, imports: { pion_rt: {} } };
const { bridge } = attachHostBridge(rt);
const send = (wire) => bridge.mb_web_a11y_tree(wire, wire.length);

const US = "\x1f";
// N id role flags x y w h label value desc low at high actions widget kids [controls activeDescendant [clip
// roleDescription current [haspopup]]]
const node = (id, role, { flags = "", x = 0, y = 0, w = 10, h = 10, label = "", value = "", description = "", actions = "", kids = [], controls = "", activeDescendant = "", roleDescription = "", current = "", haspopup = "" } = {}) => {
  const parts = ["N", id, role, flags, x, y, w, h, label, value, description, "", "", "", actions, id, kids.join(",")];
  if (controls || activeDescendant || roleDescription || current || haspopup) {
    parts.push(String(controls || ""), String(activeDescendant || ""));
  }
  if (roleDescription || current || haspopup) {
    parts.push("", roleDescription, current);
  }
  if (haspopup) {
    parts.push(haspopup);
  }
  return parts.join(US);
};
const tree = (full, nodes, focus = 0) => [`T${US}${full ? 1 : 0}${US}${focus}`, ...nodes].join("\n") + "\n";

const root = () => doc.getElementById("a11y");
const elOf = (id) => {
  const walk = (n) => {
    if (n.dataset && n.dataset.a11yId === String(id)) return n;
    for (const c of n.children) {
      const r = walk(c);
      if (r) return r;
    }
    return null;
  };
  return walk(root());
};
const leftPx = (el) => /left:([-\d.]+)px/.exec(el.style.cssText)[1];
const topPx = (el) => /top:([-\d.]+)px/.exec(el.style.cssText)[1];
const viewportCoord = (el, pick) => {
  const r = root();
  assert.ok(r && el && r.contains(el), "element must be mounted inside #a11y");
  let sum = 0;
  for (let n = el; n && n !== r; n = n.parentNode) sum += Number(pick(n));
  return String(sum);
};
const viewportLeft = (el) => viewportCoord(el, leftPx);
const viewportTop = (el) => viewportCoord(el, topPx);
const resetCssWrites = (...els) => { for (const el of els) el.cssTextWrites = 0; };

let failures = 0;
const check = (name, fn) => {
  try {
    fn();
    console.log(`[PASS] ${name}`);
  } catch (e) {
    failures++;
    console.error(`[FAIL] ${name}: ${e.message}`);
  }
};

check("a named container stays reachable with a plain, non-focusable child", () => {
  for (const role of ["Row", "Cell", "ListItem"]) {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, role, { label: "Title", kids: [2] }),
      node(2, "Text", { label: "Body" }),
    ]));
    assert.equal(elOf(1).getAttribute("aria-label"), "Title");
    assert.equal(elOf(2).parentNode, elOf(1));
    assert.equal(elOf(2).textContent, "Body");
    assert.equal(elOf(2).tabIndex, -1);
  }
});

check("a live message updates a single DOM node in place", () => {
  for (const role of ["Status", "Alert", "Timer"]) {
    send(tree(true, [node(0, "Region", { kids: [1] }), node(1, role, { label: "Start" })]));
    const live = elOf(1);
    send(tree(false, [node(1, role, { label: "End" })]));
    assert.equal(elOf(1), live);
    assert.equal(live.getAttribute("role"), role.toLowerCase());
    assert.equal(live.children.length, 0);
    assert.equal(live.textContent, "End");
    assert.equal(root().children.length, 1);
  }
});

check("two-letter state flags map to ARIA states", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1, 2, 3, 4, 5, 6, 7, 8] }),
    node(1, "Checkbox", { flags: "c" }),
    node(2, "Checkbox", { flags: "cC" }),
    node(3, "Checkbox", { flags: "cM" }),
    node(4, "Button", { flags: "e" }),
    node(5, "Button", { flags: "eE" }),
    node(6, "Button", { flags: "p" }),
    node(7, "Button", { flags: "pP" }),
    node(8, "Button", { flags: "" }),
  ]));
  assert.equal(elOf(1).getAttribute("aria-checked"), "false");
  assert.equal(elOf(2).getAttribute("aria-checked"), "true");
  assert.equal(elOf(3).getAttribute("aria-checked"), "mixed");
  assert.equal(elOf(4).getAttribute("aria-expanded"), "false");
  assert.equal(elOf(5).getAttribute("aria-expanded"), "true");
  assert.equal(elOf(6).getAttribute("aria-pressed"), "false");
  assert.equal(elOf(7).getAttribute("aria-pressed"), "true");
  for (const a of ["aria-checked", "aria-expanded", "aria-pressed"]) assert.equal(elOf(8).getAttribute(a), null, a);
  // a state turned off clears its attribute
  send(tree(false, [node(7, "Button", { flags: "" })]));
  assert.equal(elOf(7).getAttribute("aria-pressed"), null);
});

check("what can be chosen and is not says so; a radio is checked, not selected", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1, 2, 3, 4, 5] }),
    node(1, "Tab", { flags: "s" }),
    node(2, "Tab", { flags: "u" }),
    node(3, "Radio", { flags: "s" }),
    node(4, "Radio", { flags: "u" }),
    node(5, "Radio", { flags: "cC" }),
  ]));
  assert.deepEqual([1, 2, 3, 4, 5].map((id) => elOf(id).getAttribute("aria-selected")), ["true", "false", null, null, null]);
  assert.deepEqual([1, 2, 3, 4, 5].map((id) => elOf(id).getAttribute("aria-checked")), [null, null, "true", "false", "true"]);
});

check("what is chosen is said as its role says it once the role changes, the flags as they were", () => {
  const one = (role, flags) => {
    send(tree(false, [node(1, role, { flags })]));
    return [elOf(1).getAttribute("aria-selected"), elOf(1).getAttribute("aria-checked")];
  };
  send(tree(true, [node(0, "Region", { kids: [1] }), node(1, "Tab", { flags: "s" })]));
  const el = elOf(1);
  assert.deepEqual(one("Radio", "s"), [null, "true"]);
  assert.deepEqual(one("Radio", "u"), [null, "false"]);
  assert.deepEqual(one("Tab", "u"), ["false", null]);
  assert.equal(elOf(1), el, "one element all along");
});

check("a field's, a list's and a heading's own words come and go as their ARIA attributes", () => {
  const all = ["invalid", "required", "readonly", "busy", "multiselectable", "orientation", "level", "posinset", "setsize"];
  const said = (el) => all.map((a) => [a, el.getAttribute("aria-" + a)]).filter(([, v]) => v !== null).map(([a, v]) => a + "=" + v).join(" ");
  const nodes = (field, heading, list, last) => [
    node(0, "Region", { kids: [1, 2, 3, 4, 5] }),
    node(1, "TextField", { label: "Name", flags: field, actions: "tf" }),
    node(2, "Heading", { label: "Part", flags: heading }),
    node(3, "Listbox", { label: "Cities", flags: list, kids: [6, 7] }),
    node(4, "Toolbar", { label: "Side", flags: "y" }),
    node(5, "Text", { label: "Plain" }),
    node(6, "Option", { label: "Oslo", flags: "uk12/5000" }),
    node(7, "Option", { label: "Rome", flags: last }),
  ];
  send(tree(true, nodes("iro", "l3", "bnx", "sk13/0")));
  assert.equal(said(elOf(1)), "invalid=true required=true readonly=true");
  assert.equal(said(elOf(2)), "level=3");
  assert.equal(said(elOf(3)), "busy=true multiselectable=true orientation=horizontal");
  assert.equal(said(elOf(4)), "orientation=vertical");
  assert.equal(said(elOf(5)), "");
  assert.equal(said(elOf(6)), "posinset=12 setsize=5000");
  assert.equal(said(elOf(7)), "posinset=13 setsize=-1");
  send(tree(false, nodes("", "", "", "u").slice(1)));
  for (const id of [1, 2, 3, 7]) assert.equal(said(elOf(id)), "");
  // the page's own field says them while it stands for the one being written in
  const ime = new FakeElement("textarea");
  ime.id = "ime";
  doc.body.appendChild(ime);
  ime.focus();
  send([`T${US}0${US}1`, node(1, "TextField", { label: "Name", flags: "ir", actions: "tf" })].join("\n") + "\n");
  assert.equal(said(ime), "invalid=true required=true");
  send([`T${US}0${US}1`, node(1, "TextField", { label: "Name", flags: "r", actions: "tf" })].join("\n") + "\n");
  assert.equal(said(ime), "required=true");
  send(`T${US}0${US}0\n`);
  assert.equal(said(ime), "");
  doc.body.removeChild(ime);
});

check("nested Tab inside TabList: one click / Enter activates only the Tab", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "TabList", { actions: "a", kids: [2] }),
    node(2, "Tab", { actions: "a" }),
  ]));
  const tab = elOf(2);
  assert.equal(tab.parentNode, elOf(1), "Tab mounted inside its TabList");
  posted.length = 0;
  tab.dispatch("click");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 2]]);
  posted.length = 0;
  tab.dispatch("keydown", { key: "Enter" });
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 2]]);
  posted.length = 0;
  elOf(1).dispatch("click");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 1]], "the TabList itself still activates");
});

check("Enter / Space on a Button inside a Group activates only the Button", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { actions: "a", kids: [2] }),
    node(2, "Button", { actions: "a" }),
  ]));
  const btn = elOf(2);
  assert.equal(btn.tagName, "BUTTON");
  assert.equal(btn.parentNode, elOf(1));
  for (const key of ["Enter", " "]) {
    posted.length = 0;
    const ev = btn.dispatch("keydown", { key });
    assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 2]], `key ${JSON.stringify(key)}`);
    assert.ok(ev.defaultPrevented, "no native click follows");
  }
});

check("Enter / Space on a Slider inside a pressable Group activates nothing", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { actions: "a", kids: [2] }),
    node(2, "Slider", { actions: "id" }),
  ]));
  const slider = elOf(2);
  assert.equal(slider.parentNode, elOf(1));
  for (const key of ["Enter", " "]) {
    posted.length = 0;
    const ev = slider.dispatch("keydown", { key });
    assert.deepEqual(posted, [], `key ${JSON.stringify(key)} reaches no ancestor: ${JSON.stringify(posted)}`);
    assert.ok(ev.stopped, "kept from the Group");
  }
  // its own keys still step it
  posted.length = 0;
  slider.dispatch("keydown", { key: "ArrowUp" });
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["increment", 2]]);
});

check("a key on the node the app's focus is on is left to the app: nothing taken, asked or kept from the window", () => {
  const nodes = [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { actions: "af", kids: [2, 3, 4, 5] }),
    node(2, "Slider", { actions: "id" }),
    node(3, "Checkbox", { flags: "c", actions: "af" }),
    node(4, "Listbox", { actions: "f" }),
    node(5, "Button", { flags: "d", actions: "a" }),
  ];
  const keys = ["ArrowLeft", "ArrowRight", "ArrowUp", "ArrowDown", "Enter", " "];
  for (const id of [2, 3, 4, 5]) {
    send(tree(true, nodes, id));
    posted.length = 0;
    for (const key of keys) {
      const ev = elOf(id).dispatch("keydown", { key });
      assert.deepEqual(posted, [], `${JSON.stringify(key)} on node ${id}: ${JSON.stringify(posted)}`);
      assert.ok(!ev.defaultPrevented && !ev.stopped, `${JSON.stringify(key)} on node ${id} goes on to the window`);
    }
  }
  // on an element the app's focus is not on (a reader's way to it), its keys are what they ask of the app
  posted.length = 0;
  elOf(2).dispatch("keydown", { key: "ArrowRight" });
  elOf(3).dispatch("keydown", { key: " " });
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["increment", 2], ["activate", 3]]);
});

check("Space keyup on a <button> is kept: no second activation by a synthesized click", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { actions: "a", kids: [2] }),
    node(2, "Button", { actions: "a" }),
  ]));
  const btn = elOf(2);
  assert.equal(btn.tagName, "BUTTON");
  posted.length = 0;
  btn.dispatch("keydown", { key: " " });
  const up = btn.dispatch("keyup", { key: " " });
  assert.ok(up.defaultPrevented, "keyup's default (the click) prevented");
  assert.ok(up.stopped, "keyup kept from the ancestors");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 2]], "activated once");
  const upEnter = btn.dispatch("keyup", { key: "Enter" });
  assert.ok(!upEnter.defaultPrevented, "other keys' keyup left alone");
});

check("a click on a Text inside a Button activates the Button", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Button", { actions: "a", kids: [2] }),
    node(2, "Text", { label: "OK", actions: "" }),
  ]));
  assert.equal(elOf(2).parentNode, elOf(1));
  posted.length = 0;
  elOf(2).dispatch("click");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 1]]);
});

check("a Text that holds others keeps its own words, in front of them", () => {
  const read = (el) => el.childNodes.map((c) => c.nodeType === 3 ? c.data : `<${c.getAttribute("aria-label")}>`);
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Text", { label: "Read the terms first", kids: [2] }),
    node(2, "Link", { label: "the terms", actions: "af" }),
  ]));
  assert.deepEqual(read(elOf(1)), ["Read the terms first", "<the terms>"]);
  send(tree(false, [node(1, "Text", { label: "Read the notes, then the terms", kids: [3, 2] }), node(3, "Link", { label: "the notes", actions: "af" })]));
  assert.deepEqual(read(elOf(1)), ["Read the notes, then the terms", "<the notes>", "<the terms>"], "its words said again, a kid come");
  send(tree(false, [node(1, "Text", { label: "Nothing to read" })]));
  assert.deepEqual(read(elOf(1)), ["Nothing to read"], "its kids gone");
  send(tree(false, [node(1, "Text", { label: "Read this", kids: [4] }), node(4, "Link", { label: "this", actions: "af" })]));
  assert.deepEqual(read(elOf(1)), ["Read this", "<this>"], "a kid come to words alone");
  // (what is no text is named by its aria-label: none of its words left in it as others come)
  send(tree(true, [node(0, "Region", { kids: [5] }), node(5, "Group", { label: "Row" })]));
  send(tree(false, [node(5, "Group", { label: "Row", kids: [6] }), node(6, "Button", { label: "Open", actions: "a" })]));
  assert.equal(elOf(5).childNodes.filter((c) => c.nodeType === 3 && c.data).length, 0, "said twice");
});

check("a Tab turning into a Button stays inside its Group", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { kids: [2, 3] }),
    node(2, "Tab", { actions: "a" }),
    node(3, "Button", { actions: "a" }),
  ]));
  assert.equal(elOf(2).parentNode, elOf(1));
  send(tree(false, [node(2, "Button", { actions: "a" })]));
  const el = elOf(2);
  assert.equal(el.tagName, "BUTTON");
  assert.equal(el.parentNode, elOf(1), "not left under the root");
  assert.deepEqual(elOf(1).children.map((c) => Number(c.dataset.a11yId)), [2, 3]);
  // and a parent whose tag changes keeps its children
  send(tree(false, [node(1, "Button", { actions: "a", kids: [2, 3] })]));
  assert.equal(elOf(1).tagName, "BUTTON");
  assert.equal(elOf(1).parentNode, root());
  assert.deepEqual(elOf(1).children.map((c) => Number(c.dataset.a11yId)), [2, 3]);
});

check("reordered kids reorder the DOM", () => {
  const ids = (el) => el.children.map((c) => Number(c.dataset.a11yId));
  send(tree(true, [
    node(0, "Region", { kids: [2, 3, 4, 5] }),
    node(2, "Button", { label: "two" }),
    node(3, "Button", { label: "three" }),
    node(4, "Button", { label: "four" }),
    node(5, "Button", { label: "five" }),
  ]));
  assert.deepEqual(ids(root()), [2, 3, 4, 5]);
  send(tree(false, [node(0, "Region", { kids: [3, 2, 4, 5] })]));
  assert.deepEqual(ids(root()), [3, 2, 4, 5]);
  send(tree(false, [node(0, "Region", { kids: [5, 4, 3, 2] })]));
  assert.deepEqual(ids(root()), [5, 4, 3, 2]);
});

check("a parent changing meaning and place at once moves its children with it", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { label: "card", x: 10, y: 20, w: 100, h: 100, kids: [2] }),
    node(2, "Button", { label: "inner", x: 5, y: 6, w: 20, h: 20, kids: [3] }),
    node(3, "Text", { label: "deep", x: 1, y: 1, w: 5, h: 5 }),
  ]));
  assert.equal(viewportLeft(elOf(2)), "15");
  assert.equal(viewportTop(elOf(2)), "26");
  resetCssWrites(elOf(1), elOf(2), elOf(3));
  // the parent alone is told (new label + new place): children keep their relative place
  send(tree(false, [node(1, "Group", { label: "card moved", x: 110, y: 220, w: 100, h: 100, kids: [2] })]));
  assert.equal(elOf(1).cssTextWrites, 1, "parent updated once");
  assert.equal(elOf(2).cssTextWrites, 0, "child not rewritten");
  assert.equal(elOf(3).cssTextWrites, 0, "grandchild not rewritten");
  assert.equal(viewportLeft(elOf(1)), "110");
  assert.equal(viewportLeft(elOf(2)), "115", "child moves with parent");
  assert.equal(viewportTop(elOf(2)), "226");
  assert.equal(viewportLeft(elOf(3)), "116", "grandchild moves with parent");
  assert.equal(viewportTop(elOf(3)), "227");
});

check("a value is read out: of a role with a range as aria-valuetext, of any other in aria-description", () => {
  const button = { label: "Mailbox", actions: "a" };
  const said = () => [elOf(1).getAttribute("aria-label"), elOf(1).getAttribute("aria-description"), elOf(1).getAttribute("aria-valuetext")];
  const draw = (extra) => send(tree(true, [
    node(0, "Region", { kids: [1, 2] }),
    node(1, "Button", { ...button, ...extra }),
    node(2, "Slider", { label: "Volume", value: "40%", description: "Left and right to change", actions: "id" }),
  ]));
  draw({ value: "2 unread", description: "Opens the list" });
  assert.deepEqual(said(), ["Mailbox", "2 unread, Opens the list", null]);
  draw({ value: "3 unread", description: "Opens the list" });
  assert.deepEqual(said(), ["Mailbox", "3 unread, Opens the list", null], "a new value is told");
  draw({ value: "3 unread" });
  assert.deepEqual(said(), ["Mailbox", "3 unread", null]);
  draw({ label: "", value: "3 unread" });
  assert.deepEqual(said(), ["3 unread", null, null], "a value that is the name already is not said twice");
  draw({});
  assert.deepEqual(said(), ["Mailbox", null, null]);
  assert.equal(elOf(2).getAttribute("aria-valuetext"), "40%");
  assert.equal(elOf(2).getAttribute("aria-description"), "Left and right to change");
});

check("Link activates on Enter only (not Space), and non-empty labels expose aria-description", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1, 2, 3] }),
    node(1, "Link", { label: "Go", actions: "af" }),
    node(2, "Link", { label: "Here", description: "current page", actions: "" }),
    node(3, "Listbox", { label: "Audiences", description: "multi-select", actions: "f" }),
  ]));
  // Link: Space does not activate or preventDefault; Enter activates once
  const linkEl = elOf(1);
  assert.equal(linkEl.tabIndex, 0);
  posted.length = 0;
  const sp = linkEl.dispatch("keydown", { key: " " });
  assert.equal(sp.defaultPrevented, false, "Space on Link must not preventDefault");
  assert.deepEqual(posted, [], "Space on Link must not activate");
  posted.length = 0;
  const ent = linkEl.dispatch("keydown", { key: "Enter" });
  assert.equal(ent.defaultPrevented, true, "Enter on Link activates");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 1]]);

  // Current breadcrumb: no actions -> not in Tab order, aria-description preserved alongside aria-label
  const curEl = elOf(2);
  assert.equal(curEl.tabIndex, -1, "current breadcrumb must not be in Tab order");
  assert.equal(curEl.getAttribute("tabindex"), null, "current breadcrumb must not set tabindex");
  assert.equal(curEl.getAttribute("aria-label"), "Here");
  assert.equal(curEl.getAttribute("aria-description"), "current page");

  // Multi-select listbox: aria-description preserved alongside aria-label
  const lbEl = elOf(3);
  assert.equal(lbEl.getAttribute("role"), "listbox");
  assert.equal(lbEl.getAttribute("aria-label"), "Audiences");
  assert.equal(lbEl.getAttribute("aria-description"), "multi-select");

  // Link nested inside a pressable Card: Space does not activate Card or preventDefault; Enter activates Link
  send(tree(true, [
    node(0, "Region", { kids: [10] }),
    node(10, "Group", { label: "Card", actions: "af", kids: [11] }),
    node(11, "Link", { label: "Nested", actions: "af" }),
  ]));
  const nestedLink = elOf(11);
  posted.length = 0;
  const nsp = nestedLink.dispatch("keydown", { key: " " });
  assert.equal(nsp.defaultPrevented, false, "Space on nested Link must keep default behavior");
  assert.equal(nsp.stopped, true, "Space on nested Link must stop propagation to pressable ancestor");
  assert.deepEqual(posted, [], "Space on nested Link must not activate ancestor Card");
  posted.length = 0;
  const nent = nestedLink.dispatch("keydown", { key: "Enter" });
  assert.equal(nent.defaultPrevented, true, "Enter on nested Link activates Link");
  assert.deepEqual(posted.map(([, p]) => [p.action, p.id]), [["activate", 11]]);
});

check("the browser's focus stays on a control that turns itself off, and goes as the app's does", () => {
  for (const role of ["Button", "Checkbox"]) {
    doc.activeElement = doc.body;
    send(tree(true, [
      node(0, "Region", { kids: [66, 67] }),
      node(66, role, { label: "Once", actions: "af" }),
      node(67, "Button", { label: "Next", actions: "af" }),
    ], 66));
    const el = elOf(66);
    assert.equal(doc.activeElement, el);
    send(tree(false, [node(66, role, { label: "Once", flags: "d" })], 66));
    assert.equal(el.disabled, false, `${role}: a browser takes the focus from a <button> made disabled`);
    assert.equal(el.getAttribute("aria-disabled"), "true");
    assert.equal(el.tabIndex, -1, `${role}: no stop of Tab's, still able to keep the focus`);
    assert.equal(doc.activeElement, el);
    send(tree(false, [], 0));
    assert.equal(doc.activeElement, doc.body, `${role}: the app's focus let go of`);
  }
  // (a reader's own place, where the app's focus never was, is left to it)
  send(tree(false, [], 67));
  elOf(66).focus();
  send(tree(false, [], 0));
  assert.equal(doc.activeElement, elOf(66));
  doc.activeElement = doc.body;
});

check("what has the browser's focus keeps it as it and those beside it change places", () => {
  const ids = (el) => el.children.map((c) => Number(c.dataset.a11yId));
  const kids = (ks) => node(80, "Group", { label: "Links", kids: ks });
  const link = (id, more = {}) => node(id, "Link", { label: `L${id}`, actions: "af", ...more });
  // (82 has it itself; 84 holds what has it)
  for (const [has, holds] of [[82, 82], [85, 84]]) {
    doc.activeElement = doc.body;
    send(tree(true, [
      node(0, "Region", { kids: [80] }),
      kids([81, 82, 83, 84]),
      link(81), link(82), link(83), node(84, "Group", { label: "Held", kids: [85] }), link(85), link(86),
    ], has));
    const el = elOf(has);
    assert.equal(doc.activeElement, el);
    for (const ks of [[holds, 81, 83], [81, 83, holds], [83, holds, 81], [86, 83, 81, holds], [holds], [81, holds, 86]]) {
      send(tree(false, [kids(ks), ...ks.filter((k) => k !== holds).map((k) => link(k))], has));
      assert.deepEqual(ids(elOf(80)), ks, "in the order they are told");
      assert.equal(doc.activeElement, el, `${has} keeps the focus as they come to ${ks}`);
    }
    // (moved off by who uses it: left there)
    doc.activeElement = doc.body;
    send(tree(false, [kids([holds, 81]), link(81)], has));
    assert.equal(doc.activeElement, doc.body, "never taken back");
  }
});

check("haspopup comes and goes as aria-haspopup", () => {
  send(tree(true, [
    node(0, "Region", { kids: [60, 61] }),
    node(60, "Button", { label: "More", flags: "e", actions: "a", haspopup: "menu" }),
    node(61, "Link", { label: "Docs", actions: "a" }),
  ]));
  assert.equal(elOf(60).getAttribute("aria-haspopup"), "menu");
  assert.equal(elOf(61).getAttribute("aria-haspopup"), null);
  send(tree(false, [
    node(60, "Button", { label: "More", flags: "e", actions: "a" }),
    node(61, "Link", { label: "Docs", actions: "a", haspopup: "dialog" }),
  ]));
  assert.equal(elOf(60).getAttribute("aria-haspopup"), null);
  assert.equal(elOf(61).getAttribute("aria-haspopup"), "dialog");
});

check("tree, grid and row header roles; roledescription and current come and go", () => {
  send(tree(true, [
    node(0, "Region", { kids: [50, 52, 56] }),
    node(50, "Tree", { label: "Files", kids: [51] }),
    node(51, "TreeItem", { label: "src", flags: "eE", actions: "af" }),
    node(52, "Grid", { label: "December 2026", kids: [53] }),
    node(53, "Row", { kids: [54, 55] }),
    node(54, "RowHeader", { label: "Week 49" }),
    node(55, "GridCell", { label: "Monday, December 7, 2026", actions: "af", current: "date" }),
    node(56, "Group", { label: "Featured", roleDescription: "carousel" }),
  ]));
  assert.equal(elOf(50).getAttribute("role"), "tree");
  assert.equal(elOf(51).getAttribute("role"), "treeitem");
  assert.equal(elOf(52).getAttribute("role"), "grid");
  assert.equal(elOf(54).getAttribute("role"), "rowheader");
  assert.equal(elOf(55).getAttribute("role"), "gridcell");
  assert.equal(elOf(55).getAttribute("aria-current"), "date");
  assert.equal(elOf(56).getAttribute("aria-roledescription"), "carousel");
  assert.equal(elOf(56).getAttribute("aria-current"), null);
  send(tree(false, [
    node(55, "GridCell", { label: "Monday, December 7, 2026", actions: "af" }),
    node(56, "Group", { label: "Featured", current: "page" }),
  ]));
  assert.equal(elOf(55).getAttribute("aria-current"), null);
  assert.equal(elOf(56).getAttribute("aria-roledescription"), null);
  assert.equal(elOf(56).getAttribute("aria-current"), "page");
});

check("Combobox virtual focus exposes aria-controls and aria-activedescendant resolving to real element ids", () => {
  send(tree(true, [
    node(0, "Region", { kids: [20, 21] }),
    node(20, "Combobox", { label: "Item", flags: "eE", actions: "af", controls: 21, activeDescendant: 22 }),
    node(21, "Listbox", { label: "Item", kids: [22, 23] }),
    node(22, "Option", { label: "Item 1", actions: "a" }),
    node(23, "Option", { label: "Item 2", actions: "a" }),
  ]));
  const cb = elOf(20);
  const lb = elOf(21);
  const o1 = elOf(22);
  const o2 = elOf(23);
  assert.equal(lb.id, "invar-a11y-21");
  assert.equal(o1.id, "invar-a11y-22");
  assert.equal(o2.id, "invar-a11y-23");
  assert.equal(cb.getAttribute("aria-controls"), "invar-a11y-21");
  assert.equal(cb.getAttribute("aria-activedescendant"), "invar-a11y-22");
  assert.equal(doc.getElementById(cb.getAttribute("aria-controls")), lb);
  assert.equal(doc.getElementById(cb.getAttribute("aria-activedescendant")), o1);

  // Move active descendant to Option 2
  send(tree(false, [
    node(20, "Combobox", { label: "Item", flags: "eE", actions: "af", controls: 21, activeDescendant: 23 }),
  ]));
  assert.equal(cb.getAttribute("aria-controls"), "invar-a11y-21");
  assert.equal(cb.getAttribute("aria-activedescendant"), "invar-a11y-23");
  assert.equal(doc.getElementById(cb.getAttribute("aria-activedescendant")), o2);

  // Collapse and remove listbox: both attributes clear cleanly
  send(tree(false, [
    node(0, "Region", { kids: [20] }),
    node(20, "Combobox", { label: "Item", flags: "e", actions: "af" }),
  ]));
  assert.equal(cb.getAttribute("aria-controls"), null);
  assert.equal(cb.getAttribute("aria-activedescendant"), null);
});

check("editable Combobox preserves query textContent=value and lets Enter/Space bubble without activating ancestors", () => {
  send(tree(true, [
    node(0, "Region", { kids: [30, 32] }),
    node(30, "Group", { label: "Form Card", actions: "a", kids: [31] }),
    node(31, "Combobox", {
      label: "Query",
      value: "al",
      flags: "eE",
      actions: "taf",
      controls: 32,
      activeDescendant: 34,
    }),
    node(32, "Listbox", { label: "Items", kids: [33, 34] }),
    node(33, "Option", { label: "Item 1", actions: "a" }),
    node(34, "Option", { label: "Item 2", actions: "a" }),
  ]));
  const cb = elOf(31);
  assert.equal(cb.getAttribute("role"), "combobox");
  assert.equal(cb.getAttribute("aria-label"), "Query");
  assert.equal(cb.textContent, "al", "Combobox textContent must reflect value, not label");
  assert.equal(cb.getAttribute("aria-valuetext"), null, "Combobox should not emit range-only aria-valuetext");
  assert.equal(cb.getAttribute("aria-controls"), "invar-a11y-32");
  assert.equal(cb.getAttribute("aria-activedescendant"), "invar-a11y-34");

  for (const key of ["Enter", " "]) {
    posted.length = 0;
    const ev = cb.dispatch("keydown", { key });
    assert.equal(ev.defaultPrevented, false, `editable Combobox ${JSON.stringify(key)} must not preventDefault`);
    assert.equal(ev.stopped, false, `editable Combobox ${JSON.stringify(key)} must bubble to window host`);
    assert.deepEqual(posted, [], `editable Combobox ${JSON.stringify(key)} must not synthesize activate on self or Group`);
  }

  // Updating query value updates textContent cleanly while keeping aria-label
  send(tree(false, [
    node(31, "Combobox", {
      label: "Query",
      value: "alpha",
      flags: "eE",
      actions: "taf",
      controls: 32,
      activeDescendant: 34,
    }),
  ]));
  assert.equal(cb.getAttribute("aria-label"), "Query");
  assert.equal(cb.textContent, "alpha");
});

check("focused host #ime and #ime-pw receive Combobox ARIA, hide duplicate mirror, and restore on blur", () => {
  const ime = new FakeElement("textarea");
  ime.id = "ime";
  const imePw = new FakeElement("input");
  imePw.id = "ime-pw";
  doc.body.appendChild(ime);
  doc.body.appendChild(imePw);
  ime.focus();
  const wireFocused = (focusId, nodes) => [`T${US}1${US}${focusId}`, ...nodes].join("\n") + "\n";
  send(wireFocused(41, [
    node(0, "Region", { kids: [41, 42] }),
    node(41, "Combobox", {
      label: "Query",
      value: "al",
      flags: "eE",
      actions: "taf",
      controls: 42,
      activeDescendant: 44,
    }),
    node(42, "Listbox", { label: "Items", kids: [43, 44] }),
    node(43, "Option", { label: "Item 1", actions: "a" }),
    node(44, "Option", { label: "Item 2", actions: "a" }),
  ]));
  assert.equal(doc.activeElement, ime, "#ime stays focused when editing");
  assert.equal(ime.getAttribute("role"), "combobox");
  assert.equal(ime.getAttribute("aria-label"), "Query");
  assert.equal(ime.getAttribute("aria-expanded"), "true");
  assert.equal(ime.getAttribute("aria-controls"), "invar-a11y-42");
  assert.equal(ime.getAttribute("aria-activedescendant"), "invar-a11y-44");
  assert.equal(imePw.getAttribute("role"), null, "inactive #ime-pw stays clean");
  assert.equal(elOf(41).getAttribute("aria-hidden"), "true", "duplicate mirror hidden while #ime is focused");
  assert.equal(elOf(41).tabIndex, -1, "hidden duplicate mirror removed from Tab order");

  // Secret field switches active host element to #ime-pw: ARIA transfers cleanly and #ime clears
  imePw.focus();
  imePw.dispatch("focus");
  assert.equal(imePw.getAttribute("role"), "combobox");
  assert.equal(imePw.getAttribute("aria-label"), "Query");
  assert.equal(imePw.getAttribute("aria-controls"), "invar-a11y-42");
  assert.equal(imePw.getAttribute("aria-activedescendant"), "invar-a11y-44");
  assert.equal(ime.getAttribute("role"), null, "inactive #ime clears when #ime-pw takes focus");
  assert.equal(ime.getAttribute("aria-label"), null);
  assert.equal(elOf(41).getAttribute("aria-hidden"), "true");

  // Blur #ime-pw: mirror element is restored and both IME elements clear
  doc.activeElement = doc.body;
  imePw.dispatch("blur");
  assert.equal(imePw.getAttribute("role"), null);
  assert.equal(imePw.getAttribute("aria-label"), null);
  assert.equal(elOf(41).getAttribute("aria-hidden"), null, "mirror restored after IME blur");
  assert.equal(elOf(41).tabIndex, 0, "mirror tabIndex restored after IME blur");

  // Focus moves to a Button: #ime stays clean
  send(wireFocused(45, [
    node(0, "Region", { kids: [41, 45] }),
    node(41, "Combobox", { label: "Query", value: "al", flags: "e", actions: "taf" }),
    node(45, "Button", { label: "Submit", actions: "af" }),
  ]));
  assert.equal(ime.getAttribute("role"), null);
  assert.equal(ime.getAttribute("aria-label"), null);
  assert.equal(imePw.getAttribute("role"), null);
  doc.body.removeChild(ime);
  doc.body.removeChild(imePw);
});

check("a field the host makes in the old one's place goes on with its semantics (H.imeLetGo, H.imeAction)", () => {
  const made = () => Object.assign(new FakeElement("textarea"), { id: "ime" });
  let ime = made();
  doc.body.appendChild(ime);
  ime.focus();
  send([`T${US}1${US}41`, node(0, "Region", { kids: [41] }), node(41, "TextField", { label: "Query", value: "al", actions: "taf" })].join("\n") + "\n");
  assert.equal(ime.getAttribute("aria-label"), "Query");
  // (in the page as the old one is blurred, imeAnew in web/host.js: that is when it is found); focused at once, or later
  for (const [call, later] of [["imeLetGo", false], ["imeLetGo", true], ["imeAction", true]]) {
    const old = ime, focus = () => { doc.activeElement = ime; ime.dispatch("focus"); };
    globalThis.__mbhost[call] = () => {
      ime = made();
      doc.body.removeChild(old);
      doc.body.appendChild(ime);
      doc.activeElement = doc.body;
      old.dispatch("blur");
      if (!later) focus();
    };
    if (call === "imeLetGo") bridge.mb_web_ime_let_go();
    else bridge.mb_web_ime_action(3);
    if (later) focus();
    assert.equal(ime.getAttribute("aria-label"), "Query", `${call}, focused ${later ? "later" : "at once"}`);
    assert.equal(elOf(41).getAttribute("aria-hidden"), "true", "its duplicate still hidden");
    delete globalThis.__mbhost[call];
  }
  doc.activeElement = doc.body;
  ime.dispatch("blur");
  assert.equal(ime.getAttribute("aria-label"), null, "and lets go of them as the one before did");
  assert.equal(elOf(41).getAttribute("aria-hidden"), null);
  doc.body.removeChild(ime);
});

const withFakeClock = (fn) => {
  const origDateNow = Date.now;
  const origPerf = globalThis.performance;
  const origPerfNowDesc = origPerf ? Object.getOwnPropertyDescriptor(origPerf, "now") : null;
  const hasPerfNow = !!(origPerf && typeof origPerf.now === "function");
  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;
  let monoNow = 1000;
  let wallNow = 1000;
  let nextId = 1;
  const timers = new Map();
  Date.now = () => wallNow;
  if (hasPerfNow) {
    Object.defineProperty(origPerf, "now", {
      configurable: true,
      writable: true,
      value: () => monoNow,
    });
  }
  globalThis.setTimeout = (cb, ms = 0) => {
    const id = nextId++;
    timers.set(id, { id, cb, runAt: monoNow + Math.max(0, Number(ms) || 0) });
    return id;
  };
  globalThis.clearTimeout = (id) => { timers.delete(id); };
  const advanceBy = (ms) => {
    const target = monoNow + ms;
    while (true) {
      let earliest = null;
      for (const t of timers.values()) {
        if (t.runAt <= target && (!earliest || t.runAt < earliest.runAt || (t.runAt === earliest.runAt && t.id < earliest.id))) {
          earliest = t;
        }
      }
      if (!earliest) break;
      const dt = earliest.runAt - monoNow;
      monoNow = earliest.runAt;
      wallNow += dt;
      timers.delete(earliest.id);
      earliest.cb();
    }
    const rem = target - monoNow;
    monoNow = target;
    wallNow += rem;
  };
  const pendingCount = () => timers.size;
  const setWallNow = (t) => { wallNow = t; };
  try {
    fn({ advanceBy, pendingCount, setWallNow, getNow: () => monoNow, getWallNow: () => wallNow });
  } finally {
    Date.now = origDateNow;
    if (hasPerfNow) {
      if (origPerfNowDesc) Object.defineProperty(origPerf, "now", origPerfNowDesc);
      else delete origPerf.now;
    }
    globalThis.setTimeout = origSetTimeout;
    globalThis.clearTimeout = origClearTimeout;
  }
};

check("#a11y root container sets contain:strict;", () => {
  send(tree(true, [node(0, "Region", { kids: [1] }), node(1, "Button", { label: "Go" })]));
  assert.match(root().style.cssText, /(?:^|;)contain:strict(?:;|$)/);
});

check("#a11y mirror nodes set contain:layout style; without paint/strict clipping", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { label: "list", kids: [2] }),
    node(2, "Button", { label: "Go" }),
  ]));
  for (const el of [elOf(1), elOf(2)]) {
    const css = el.style.cssText;
    assert.match(css, /(?:^|;)contain:layout style(?:;|$)/);
    assert.doesNotMatch(css, /(?:^|;)contain:(?:strict|paint)(?:;|$)/);
  }
});

const assertLeafClipStyle = (el, msg = "") => {
  const css = el.style.cssText;
  assert.match(css, /(?:^|;)contain:layout style(?:;|$)/, msg);
  assert.doesNotMatch(css, /(?:^|;)contain:(?:strict|paint)(?:;|$)/, msg);
  assert.match(css, /(?:^|;)overflow:hidden(?:;|$)/, msg);
  assert.match(css, /(?:^|;)white-space:nowrap(?:;|$)/, msg);
  assert.match(css, /(?:^|;)box-sizing:border-box(?:;|$)/, msg);
};

const assertContainerNoClipStyle = (el, msg = "") => {
  const css = el.style.cssText;
  assert.match(css, /(?:^|;)contain:layout style(?:;|$)/, msg);
  assert.doesNotMatch(css, /(?:^|;)contain:(?:strict|paint)(?:;|$)/, msg);
  assert.doesNotMatch(css, /(?:^|;)overflow:hidden(?:;|$)/, msg);
  assert.doesNotMatch(css, /(?:^|;)white-space:nowrap(?:;|$)/, msg);
  assert.doesNotMatch(css, /(?:^|;)box-sizing:border-box(?:;|$)/, msg);
};

check("leaf mirror nodes clip text overflow while containers keep overflow visible", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1, 2, 3, 4, 5, 6] }),
    node(1, "Button", { label: "Export document to disk", x: 0, y: 0, w: 40, h: 24, actions: "a" }),
    node(2, "Text", { label: "Long narrow leaf label", x: 48, y: 0, w: 40, h: 24 }),
    node(3, "Link", { label: "Open full settings", x: 96, y: 0, w: 40, h: 24, actions: "af" }),
    node(4, "Group", { label: "panel", x: 0, y: 40, w: 40, h: 24, kids: [41] }),
    node(41, "Checkbox", { label: "Enable", x: 50, y: 0, w: 40, h: 24, flags: "c", actions: "a" }),
    node(5, "Button", { label: "Composite", x: 0, y: 80, w: 40, h: 24, actions: "a", kids: [51] }),
    node(51, "Text", { label: "Inner", x: 0, y: 0, w: 40, h: 24 }),
    node(6, "Text", { label: "Read terms", x: 0, y: 120, w: 40, h: 24, kids: [61] }),
    node(61, "Link", { label: "terms", x: 50, y: 0, w: 40, h: 24, actions: "af" }),
  ]));
  for (const id of [1, 2, 3, 41, 51, 61]) {
    assertLeafClipStyle(elOf(id), `leaf node ${id} must clip overflow`);
  }
  for (const id of [4, 5, 6]) {
    assertContainerNoClipStyle(elOf(id), `container node ${id} must not clip children`);
  }
});

check("leaf <-> container transitions at unchanged geometry update clipping on immediate and debounced paths", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    // 1) Immediate path: leaf -> container -> leaf at identical x/y/w/h
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a" }),
    ]));
    const btn = elOf(1);
    assertLeafClipStyle(btn, "starts as clipped leaf");
    resetCssWrites(btn);

    send(tree(false, [
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a" }),
    ]));
    assert.equal(btn.cssTextWrites, 0, "unchanged leaf skips cssText write");

    send(tree(false, [
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a", kids: [2] }),
      node(2, "Text", { label: "Sub", x: 50, y: 0, w: 40, h: 24 }),
    ]));
    assert.equal(btn.cssTextWrites, 1, "leaf -> container rewrites cssText even with identical geometry");
    assertContainerNoClipStyle(btn, "container removes leaf clipping immediately");
    assertLeafClipStyle(elOf(2), "child leaf is clipped");

    resetCssWrites(btn);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a", kids: [2] }),
    ]));
    assert.equal(btn.cssTextWrites, 0, "unchanged container skips cssText write");

    send(tree(false, [
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a", kids: [] }),
    ]));
    assert.equal(btn.cssTextWrites, 1, "container -> leaf rewrites cssText even with identical geometry");
    assertLeafClipStyle(btn, "leaf restores clipping immediately");

    // 2) Debounce path: pending move cancelled by leaf -> container at original coords,
    //    then subsequent debounced moves preserve container and leaf styles respectively.
    resetCssWrites(btn);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 55, y: 20, w: 40, h: 24, actions: "a" }),
    ]));
    assert.equal(pendingCount(), 1);
    assert.equal(btn.cssTextWrites, 0, "pure geometry move stays debounced");
    advanceBy(100);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 10, y: 20, w: 40, h: 24, actions: "a", kids: [3] }),
      node(3, "Link", { label: "Help", x: 48, y: 0, w: 40, h: 24, actions: "af" }),
    ]));
    assert.equal(pendingCount(), 0, "switching to container flushes immediately and clears pending timer");
    assert.equal(btn.cssTextWrites, 1);
    assert.equal(leftPx(btn), "10");
    assertContainerNoClipStyle(btn, "pending move interrupted by container switch drops clipping");
    advanceBy(1000);
    assert.equal(btn.cssTextWrites, 1, "no stale flush afterwards");

    resetCssWrites(btn);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 30, y: 20, w: 40, h: 24, actions: "a", kids: [3] }),
    ]));
    assert.equal(pendingCount(), 1);
    advanceBy(249);
    assert.equal(btn.cssTextWrites, 0);
    advanceBy(1);
    assert.equal(pendingCount(), 0);
    assert.equal(btn.cssTextWrites, 1);
    assert.equal(leftPx(btn), "30");
    assertContainerNoClipStyle(btn, "debounced flush after container switch keeps overflow visible");

    resetCssWrites(btn);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 30, y: 20, w: 40, h: 24, actions: "a", kids: [] }),
    ]));
    assert.equal(btn.cssTextWrites, 1);
    assertLeafClipStyle(btn, "container -> leaf at x=30 restores clipping immediately");
    resetCssWrites(btn);
    send(tree(false, [
      node(1, "Button", { label: "Action", x: 60, y: 20, w: 40, h: 24, actions: "a", kids: [] }),
    ]));
    assert.equal(pendingCount(), 1);
    advanceBy(249);
    assert.equal(btn.cssTextWrites, 0);
    advanceBy(1);
    assert.equal(pendingCount(), 0);
    assert.equal(btn.cssTextWrites, 1);
    assert.equal(leftPx(btn), "60");
    assertLeafClipStyle(btn, "debounced flush after leaf switch keeps clipping");

    // 3) Role tag replacement at unchanged coords preserves leaf vs container clip
    send(tree(true, [
      node(0, "Region", { kids: [10, 20] }),
      node(10, "Tab", { label: "One", x: 12, y: 24, w: 40, h: 24, actions: "a" }),
      node(20, "Tab", { label: "Two", x: 60, y: 24, w: 40, h: 24, actions: "a", kids: [21] }),
      node(21, "Text", { label: "Inner", x: 50, y: 0, w: 40, h: 24 }),
    ]));
    send(tree(false, [
      node(10, "Button", { label: "One", x: 12, y: 24, w: 40, h: 24, actions: "a" }),
      node(20, "Button", { label: "Two", x: 60, y: 24, w: 40, h: 24, actions: "a", kids: [21] }),
    ]));
    assert.equal(elOf(10).tagName, "BUTTON");
    assert.equal(elOf(20).tagName, "BUTTON");
    assertLeafClipStyle(elOf(10), "replaced leaf keeps clipping");
    assertContainerNoClipStyle(elOf(20), "replaced container keeps overflow visible");

    // 4) Reparented node switching leaf -> container in the same batch at unchanged local coords
    send(tree(true, [
      node(0, "Region", { kids: [100, 101] }),
      node(100, "Group", { label: "A", x: 0, y: 0, w: 100, h: 100, kids: [102] }),
      node(101, "Group", { label: "B", x: 120, y: 0, w: 100, h: 100, kids: [] }),
      node(102, "Button", { label: "Item", x: 4, y: 8, w: 40, h: 24, actions: "a" }),
    ]));
    const item = elOf(102);
    assertLeafClipStyle(item, "reparent source starts clipped");
    resetCssWrites(item);
    send(tree(false, [
      node(100, "Group", { label: "A", x: 0, y: 0, w: 100, h: 100, kids: [] }),
      node(101, "Group", { label: "B", x: 120, y: 0, w: 100, h: 100, kids: [102] }),
      node(102, "Button", { label: "Item", x: 4, y: 8, w: 40, h: 24, actions: "a", kids: [103] }),
      node(103, "Text", { label: "Kid", x: 50, y: 0, w: 40, h: 24 }),
    ]));
    assert.equal(item.parentNode, elOf(101));
    assert.equal(item.cssTextWrites, 1);
    assertContainerNoClipStyle(item, "reparented leaf -> container removes clipping");
    assertLeafClipStyle(elOf(103), "new kid is clipped");
  });
});

check("trailing debounce: 500ms of 60fps scroll performs 0 writes, then flushes parent once at +250ms", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "list", x: 0, y: 0, w: 300, h: 400, kids: [2] }),
      node(2, "Button", { label: "row", x: 10, y: 20, w: 100, h: 40, kids: [3] }),
      node(3, "Text", { label: "caption", x: 4, y: 6, w: 50, h: 16 }),
    ]));
    const p = elOf(1), c = elOf(2), g = elOf(3);
    resetCssWrites(p, c, g);
    let y = 0;
    for (let t = 0; t < 500; t += 16) {
      y -= 12;
      send(tree(false, [node(1, "Group", { label: "list", x: 0, y, w: 300, h: 400, kids: [2] })]));
      assert.equal(p.cssTextWrites + c.cssTextWrites + g.cssTextWrites, 0, `no DOM write during scroll at t=${t}`);
      if (t + 16 < 500) advanceBy(16);
    }
    assert.equal(pendingCount(), 1, "one debounced timer pending after scroll");
    advanceBy(249);
    assert.equal(p.cssTextWrites + c.cssTextWrites + g.cssTextWrites, 0, "still debounced at +249ms");
    advanceBy(1);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites, 1, "parent updated once");
    assert.equal(c.cssTextWrites, 0, "child not rewritten");
    assert.equal(g.cssTextWrites, 0, "grandchild not rewritten");
    assert.match(p.style.cssText, /^position:absolute;/);
    assert.match(c.style.cssText, /^position:absolute;/);
    assert.match(g.style.cssText, /^position:absolute;/);
    assert.equal(viewportTop(p), String(y));
    assert.equal(viewportTop(c), String(y + 20));
    assert.equal(viewportTop(g), String(y + 26));
    assert.equal(viewportLeft(g), "14");
  });
});

check("max-wait cap prevents starvation during continuous >1000ms animation", () => {
  withFakeClock(({ advanceBy, pendingCount, getNow }) => {
    const start = getNow();
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "anim", x: 0, y: 0, w: 200, h: 200, kids: [2] }),
      node(2, "Text", { label: "dot", x: 5, y: 7, w: 10, h: 10 }),
    ]));
    const p = elOf(1), c = elOf(2);
    resetCssWrites(p, c);
    let y = 0;
    for (let elapsed = 0; elapsed <= 1000; elapsed += 16) {
      y += 3;
      send(tree(false, [node(1, "Group", { label: "anim", x: 0, y, w: 200, h: 200, kids: [2] })]));
      assert.equal(p.cssTextWrites + c.cssTextWrites, 0, `no flush before 1000ms (t=${elapsed})`);
      const step = Math.min(16, 1000 - (getNow() - start));
      if (step > 0) advanceBy(step);
      else break;
    }
    assert.equal(getNow() - start, 1000);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites, 1, "max-wait flushed parent exactly at 1000ms");
    assert.equal(c.cssTextWrites, 0, "child not rewritten on parent max-wait flush");
    assert.equal(viewportTop(p), String(y));
    assert.equal(viewportTop(c), String(y + 7));
    // continuing past 1000ms starts a fresh window and flushes again after trailing debounce
    y += 10;
    send(tree(false, [node(1, "Group", { label: "anim", x: 0, y, w: 200, h: 200, kids: [2] })]));
    advanceBy(250);
    assert.equal(p.cssTextWrites, 2);
    assert.equal(c.cssTextWrites, 0);
    assert.equal(viewportTop(c), String(y + 7));
  });
});

check("scrolling away and back within debounce window performs 0 DOM writes on flush", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "scroller", x: 10, y: 20, w: 200, h: 200, kids: [2] }),
      node(2, "Button", { label: "item", x: 4, y: 8, w: 80, h: 30, kids: [3] }),
      node(3, "Text", { label: "lbl", x: 2, y: 3, w: 40, h: 12 }),
    ]));
    const p = elOf(1), c = elOf(2), g = elOf(3);
    resetCssWrites(p, c, g);
    send(tree(false, [node(1, "Group", { label: "scroller", x: 10, y: -180, w: 200, h: 200, kids: [2] })]));
    advanceBy(32);
    send(tree(false, [node(1, "Group", { label: "scroller", x: 10, y: 20, w: 200, h: 200, kids: [2] })]));
    advanceBy(250);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites + c.cssTextWrites + g.cssTextWrites, 0, "no-op short circuit skipped all cssText writes");
    assert.equal(viewportTop(p), "20");
    assert.equal(viewportTop(c), "28");
    assert.equal(viewportTop(g), "31");
  });
});

check("semanticChanged updates node synchronously and cancels idle geometry timer", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "card", x: 10, y: 20, w: 100, h: 100, kids: [2] }),
      node(2, "Button", { label: "inner", x: 5, y: 6, w: 20, h: 20, kids: [3] }),
      node(3, "Text", { label: "deep", x: 1, y: 1, w: 5, h: 5 }),
    ]));
    const p = elOf(1), c = elOf(2), g = elOf(3);
    resetCssWrites(p, c, g);
    // first schedule a pure geometry move
    send(tree(false, [node(1, "Group", { label: "card", x: 50, y: 60, w: 100, h: 100, kids: [2] })]));
    assert.equal(pendingCount(), 1);
    assert.equal(p.cssTextWrites + c.cssTextWrites + g.cssTextWrites, 0);
    // now change label + position together
    send(tree(false, [node(1, "Group", { label: "card renamed", x: 110, y: 220, w: 100, h: 100, kids: [2] })]));
    assert.equal(pendingCount(), 0, "pending geometry timer cancelled once queue drained");
    assert.equal(p.cssTextWrites, 1);
    assert.equal(c.cssTextWrites, 0, "child not rewritten");
    assert.equal(g.cssTextWrites, 0, "grandchild not rewritten");
    assert.equal(viewportLeft(p), "110");
    assert.equal(viewportLeft(c), "115");
    assert.equal(viewportTop(g), "227");
    advanceBy(1000);
    assert.equal(p.cssTextWrites + c.cssTextWrites + g.cssTextWrites, 1, "no extra flush afterwards");

    // semantic change on child leaves parent's pending timer alive and short-circuits child on flush
    resetCssWrites(p, c, g);
    send(tree(false, [node(1, "Group", { label: "card renamed", x: 130, y: 240, w: 100, h: 100, kids: [2] })]));
    assert.equal(pendingCount(), 1);
    send(tree(false, [node(2, "Button", { label: "inner updated", x: 7, y: 8, w: 20, h: 20, kids: [3] })]));
    assert.equal(pendingCount(), 1, "parent still pending");
    assert.equal(p.cssTextWrites, 0);
    assert.equal(c.cssTextWrites, 1);
    assert.equal(g.cssTextWrites, 0, "grandchild not rewritten");
    assert.equal(leftPx(c), "7");
    assert.equal(viewportLeft(c), "117", "stays aligned with parent until parent flushes");
    assert.equal(viewportTop(g), "229", "grandchild follows child under current parent");
    advanceBy(250);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites, 1, "parent flushed on schedule");
    assert.equal(c.cssTextWrites, 1, "child short-circuited with 0 extra writes");
    assert.equal(g.cssTextWrites, 0, "grandchild not rewritten on flush");
    assert.equal(viewportLeft(c), "137");
    assert.equal(viewportTop(g), "249");
  });
});

check("full reset and node removal clear pending geometry, timer, and max-wait baseline", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    const keepPendingUntil900 = (id, label, el) => {
      for (let t = 0; t <= 900; t += 150) {
        send(tree(false, [node(id, "Group", { label, x: 0, y: 10 + t, w: 50, h: 50 })]));
        assert.equal(pendingCount(), 1, `timer stays pending at t=${t}`);
        assert.equal(el.cssTextWrites, 0, `no flush before reset/removal at t=${t}`);
        if (t < 900) advanceBy(150);
      }
    };

    // 1) full === true reset while timer is live at t=900ms (max-wait remaining = 100ms)
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "old", x: 0, y: 0, w: 50, h: 50 }),
    ]));
    const oldEl = elOf(1);
    resetCssWrites(oldEl);
    keepPendingUntil900(1, "old", oldEl);
    send(tree(true, [
      node(0, "Region", { kids: [2] }),
      node(2, "Group", { label: "fresh", x: 0, y: 0, w: 50, h: 50 }),
    ]));
    assert.equal(pendingCount(), 0, "full reset cancelled timer");
    const freshEl = elOf(2);
    resetCssWrites(oldEl, freshEl);
    // max-wait baseline was cleared (if stale at t=900ms, remaining would be 100ms and fire by +150ms)
    send(tree(false, [node(2, "Group", { label: "fresh", x: 0, y: 40, w: 50, h: 50 })]));
    advanceBy(150);
    assert.equal(freshEl.cssTextWrites, 0, "fresh 250ms debounce window started after full reset");
    assert.equal(oldEl.cssTextWrites, 0, "old node never flushed after full reset");
    advanceBy(100);
    assert.equal(freshEl.cssTextWrites, 1);
    assert.equal(oldEl.cssTextWrites, 0);
    advanceBy(1000);
    assert.equal(oldEl.cssTextWrites, 0, "no stale flush after full reset");
    assert.equal(freshEl.cssTextWrites, 1);

    // 2) non-full node removal while timer is live at t=900ms (max-wait remaining = 100ms)
    resetCssWrites(freshEl);
    keepPendingUntil900(2, "fresh", freshEl);
    send(tree(false, [node(0, "Region", { kids: [] })]));
    assert.equal(pendingCount(), 0, "removing last pending node cancelled timer");
    // ensure max-wait baseline was also reset for future nodes
    send(tree(false, [
      node(0, "Region", { kids: [3] }),
      node(3, "Group", { label: "next", x: 0, y: 0, w: 50, h: 50 }),
    ]));
    const nextEl = elOf(3);
    resetCssWrites(freshEl, nextEl);
    send(tree(false, [node(3, "Group", { label: "next", x: 0, y: 30, w: 50, h: 50 })]));
    advanceBy(150);
    assert.equal(nextEl.cssTextWrites, 0, "fresh 250ms debounce window after node removal");
    assert.equal(freshEl.cssTextWrites, 0, "removed node never flushed");
    advanceBy(100);
    assert.equal(nextEl.cssTextWrites, 1);
    assert.equal(freshEl.cssTextWrites, 0);
    advanceBy(1000);
    assert.equal(freshEl.cssTextWrites, 0);
    assert.equal(nextEl.cssTextWrites, 1);
  });
});

check("reparenting moves subtree to new parent with 0 cssText writes when local coords are unchanged and preserves unrelated timer", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1, 2, 4] }),
      node(1, "Group", { label: "A", x: 10, y: 0, w: 100, h: 100, kids: [3] }),
      node(2, "Group", { label: "B", x: 200, y: 0, w: 100, h: 100, kids: [] }),
      node(3, "Button", { label: "C", x: 5, y: 6, w: 20, h: 20, kids: [5] }),
      node(5, "Text", { label: "E", x: 2, y: 3, w: 10, h: 10 }),
      node(4, "Group", { label: "D", x: 50, y: 50, w: 40, h: 40 }),
    ]));
    const a = elOf(1), b = elOf(2), c = elOf(3), d = elOf(4), e = elOf(5);
    assert.equal(viewportLeft(c), "15");
    assert.equal(viewportLeft(e), "17");
    resetCssWrites(a, b, c, d, e);

    // Move A and unrelated node D (pure geometry, within debounce window)
    send(tree(false, [
      node(1, "Group", { label: "A", x: 20, y: 0, w: 100, h: 100, kids: [3] }),
      node(4, "Group", { label: "D", x: 80, y: 50, w: 40, h: 40 }),
    ]));
    assert.equal(pendingCount(), 1);
    assert.equal(a.cssTextWrites + b.cssTextWrites + c.cssTextWrites + d.cssTextWrites + e.cssTextWrites, 0);
    advanceBy(100);

    // Reparent C from A to B; neither B's geometry nor C/E are sent in batch
    send(tree(false, [
      node(1, "Group", { label: "A", x: 20, y: 0, w: 100, h: 100, kids: [] }),
      node(2, "Group", { label: "B", x: 200, y: 0, w: 100, h: 100, kids: [3] }),
    ]));
    assert.equal(c.parentNode, b);
    assert.equal(viewportLeft(c), "205", "reparented child placed under B immediately");
    assert.equal(viewportTop(c), "6");
    assert.equal(viewportLeft(e), "207", "reparented descendant placed under B immediately");
    assert.equal(viewportTop(e), "9");
    assert.equal(c.cssTextWrites, 0, "local coordinates unchanged on reparent");
    assert.equal(e.cssTextWrites, 0, "descendant not rewritten on reparent");
    assert.equal(pendingCount(), 1, "unrelated dirty node D keeps its pending timer");
    assert.equal(d.cssTextWrites, 0);
    assert.equal(viewportLeft(d), "50");

    // Unrelated node D flushes on schedule without rewriting reparented subtree
    advanceBy(150);
    assert.equal(pendingCount(), 0);
    assert.equal(d.cssTextWrites, 1);
    assert.equal(viewportLeft(d), "80");
    assert.equal(c.cssTextWrites, 0);
    assert.equal(e.cssTextWrites, 0);
  });
});

check("max-wait cap uses monotonic clock and is unaffected by Date.now() rollback", () => {
  withFakeClock(({ advanceBy, pendingCount, getNow, getWallNow, setWallNow }) => {
    const start = getNow();
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "anim", x: 0, y: 0, w: 200, h: 200, kids: [2] }),
      node(2, "Text", { label: "dot", x: 5, y: 7, w: 10, h: 10 }),
    ]));
    const p = elOf(1), c = elOf(2);
    resetCssWrites(p, c);
    let y = 0;
    let rolledBack = false;
    for (let elapsed = 0; elapsed <= 1000; elapsed += 16) {
      if (!rolledBack && getNow() - start >= 700) {
        setWallNow(getWallNow() - 5000);
        rolledBack = true;
      }
      y += 3;
      send(tree(false, [node(1, "Group", { label: "anim", x: 0, y, w: 200, h: 200, kids: [2] })]));
      assert.equal(p.cssTextWrites + c.cssTextWrites, 0, `no flush before monotonic 1000ms (t=${elapsed})`);
      const step = Math.min(16, 1000 - (getNow() - start));
      if (step > 0) advanceBy(step);
      else break;
    }
    assert.equal(rolledBack, true);
    assert.equal(getNow() - start, 1000);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites, 1, "flushed at monotonic 1000ms despite wall-clock rollback");
    assert.equal(c.cssTextWrites, 0, "child not rewritten");
    assert.equal(viewportTop(p), String(y));
    assert.equal(viewportTop(c), String(y + 7));
  });
});

check("role tag replacement always writes cssText to the new element even at identical coordinates", () => {
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Tab", { label: "Home", x: 12, y: 24, w: 80, h: 32, actions: "a" }),
  ]));
  const oldEl = elOf(1);
  assert.equal(oldEl.tagName, "DIV");
  assert.equal(viewportLeft(oldEl), "12");
  assert.equal(viewportTop(oldEl), "24");
  send(tree(false, [
    node(1, "Button", { label: "Home", x: 12, y: 24, w: 80, h: 32, actions: "a" }),
  ]));
  const newEl = elOf(1);
  assert.notEqual(newEl, oldEl);
  assert.equal(newEl.tagName, "BUTTON");
  assert.equal(newEl.cssTextWrites, 1, "new element received cssText");
  assert.match(newEl.style.cssText, /position:absolute;left:12px;top:24px;width:80px;height:32px;/);
});

check("flush handles child queued before parent and deep >64 ancestor chains accurately", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "p", x: 10, y: 20, w: 100, h: 100, kids: [2] }),
      node(2, "Button", { label: "c", x: 5, y: 6, w: 20, h: 20 }),
    ]));
    const p = elOf(1), c = elOf(2);
    resetCssWrites(p, c);
    // queue child first, then parent
    send(tree(false, [node(2, "Button", { label: "c", x: 15, y: 16, w: 20, h: 20 })]));
    send(tree(false, [node(1, "Group", { label: "p", x: 100, y: 200, w: 100, h: 100, kids: [2] })]));
    advanceBy(250);
    assert.equal(pendingCount(), 0);
    assert.equal(p.cssTextWrites, 1);
    assert.equal(c.cssTextWrites, 1);
    assert.equal(viewportLeft(p), "100");
    assert.equal(viewportTop(p), "200");
    assert.equal(viewportLeft(c), "115");
    assert.equal(viewportTop(c), "216");

    // 70-deep chain accumulates local offsets accurately through DOM nesting
    const deepNodes = [node(0, "Region", { kids: [1] })];
    for (let i = 1; i <= 70; i++) {
      deepNodes.push(node(i, "Group", { label: `n${i}`, x: 1, y: 2, w: 10, h: 10, kids: i < 70 ? [i + 1] : [] }));
    }
    send(tree(true, deepNodes));
    const leaf = elOf(70);
    assert.equal(viewportLeft(leaf), "70");
    assert.equal(viewportTop(leaf), "140");
    resetCssWrites(leaf);
    send(tree(false, [node(70, "Group", { label: "n70", x: 11, y: 22, w: 10, h: 10 })]));
    advanceBy(250);
    assert.equal(leaf.cssTextWrites, 1);
    assert.equal(viewportLeft(leaf), "80");
    assert.equal(viewportTop(leaf), "160");
  });
});

check("virtual list scroll mounting/unmounting a card keeps siblings debounced and places new card immediately", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1] }),
      node(1, "Group", { label: "list", x: 0, y: 0, w: 320, h: 400, kids: [10, 11, 12] }),
      node(10, "Group", { label: "card-0", x: 0, y: 0, w: 300, h: 80, kids: [100] }),
      node(100, "Text", { label: "old", x: 10, y: 12, w: 100, h: 16 }),
      node(11, "Group", { label: "card-1", x: 0, y: 100, w: 300, h: 80, kids: [110] }),
      node(110, "Text", { label: "keep-1", x: 10, y: 14, w: 100, h: 16 }),
      node(12, "Group", { label: "card-2", x: 0, y: 200, w: 300, h: 80, kids: [120] }),
      node(120, "Text", { label: "keep-2", x: 10, y: 16, w: 100, h: 16 }),
    ]));
    const list = elOf(1);
    const oldCard = elOf(10), oldChild = elOf(100);
    const keep1 = elOf(11), keep1Child = elOf(110);
    const keep2 = elOf(12), keep2Child = elOf(120);
    resetCssWrites(list, oldCard, oldChild, keep1, keep1Child, keep2, keep2Child);
    const prevTreeLen = root().dataset.treeLen;

    // Scroll frame: list moves y 0 -> -40, unmounts card 10, mounts card 13 with descendant 130.
    const scrollWire = tree(false, [
      node(1, "Group", { label: "list", x: 0, y: -40, w: 320, h: 400, kids: [11, 12, 13] }),
      node(13, "Group", { label: "card-3", x: 0, y: 300, w: 300, h: 80, kids: [130] }),
      node(130, "Text", { label: "new-3", x: 10, y: 18, w: 100, h: 16 }),
    ]);
    send(scrollWire);

    // Unmounted card removed and DOM order matches kids.
    assert.equal(elOf(10), null);
    assert.equal(elOf(100), null);
    assert.equal(oldCard.parentNode, null);
    assert.equal(oldChild.parentNode, null);
    assert.deepEqual(list.children.map((c) => Number(c.dataset.a11yId)), [11, 12, 13]);
    assert.equal(root().dataset.treeLen, String(scrollWire.length));
    assert.notEqual(root().dataset.treeLen, prevTreeLen);

    // Scroll container and unchanged siblings/descendants stay debounced on the scroll frame.
    assert.equal(pendingCount(), 1);
    assert.equal(
      list.cssTextWrites + keep1.cssTextWrites + keep1Child.cssTextWrites + keep2.cssTextWrites + keep2Child.cssTextWrites,
      0,
      "unchanged siblings and scroll container must not flush synchronously",
    );
    assert.equal(oldCard.cssTextWrites + oldChild.cssTextWrites, 0);

    // Newly mounted card and descendant immediately receive local coordinates aligned with the live list.
    const newCard = elOf(13), newChild = elOf(130);
    assert.equal(newCard.cssTextWrites, 1);
    assert.equal(newChild.cssTextWrites, 1);
    assert.equal(leftPx(newCard), "0");
    assert.equal(topPx(newCard), "300");
    assert.equal(leftPx(newChild), "10");
    assert.equal(topPx(newChild), "18");
    assert.equal(viewportTop(newCard), "300", "stays aligned with debounced list");
    assert.equal(viewportTop(newChild), "318");

    // Still debounced at +249ms.
    advanceBy(249);
    assert.equal(
      list.cssTextWrites + keep1.cssTextWrites + keep1Child.cssTextWrites + keep2.cssTextWrites + keep2Child.cssTextWrites,
      0,
      "still debounced at +249ms",
    );

    // At +250ms, only container flushes once; all siblings/descendants incur 0 extra writes.
    advanceBy(1);
    assert.equal(pendingCount(), 0);
    assert.equal(list.cssTextWrites, 1);
    assert.equal(keep1.cssTextWrites, 0, "sibling not rewritten");
    assert.equal(keep1Child.cssTextWrites, 0, "sibling descendant not rewritten");
    assert.equal(keep2.cssTextWrites, 0, "sibling not rewritten");
    assert.equal(keep2Child.cssTextWrites, 0, "sibling descendant not rewritten");
    assert.equal(viewportTop(list), "-40");
    assert.equal(viewportTop(keep1), "60");
    assert.equal(viewportTop(keep1Child), "74");
    assert.equal(viewportTop(keep2), "160");
    assert.equal(viewportTop(keep2Child), "176");
    assert.equal(viewportTop(newCard), "260");
    assert.equal(viewportTop(newChild), "278");
    assert.equal(newCard.cssTextWrites, 1, "new card short-circuits with 0 extra writes on flush");
    assert.equal(newChild.cssTextWrites, 1, "new card descendant short-circuits with 0 extra writes on flush");
    assert.equal(oldCard.cssTextWrites + oldChild.cssTextWrites, 0);
  });
});

check("unrelated node add/remove in the same batch does not break another scroller's debounce", () => {
  withFakeClock(({ advanceBy, pendingCount }) => {
    send(tree(true, [
      node(0, "Region", { kids: [1, 20] }),
      node(1, "Group", { label: "scroller", x: 0, y: 0, w: 300, h: 400, kids: [2] }),
      node(2, "Button", { label: "row", x: 12, y: 20, w: 200, h: 40, kids: [3] }),
      node(3, "Text", { label: "title", x: 4, y: 6, w: 120, h: 16 }),
      node(20, "Text", { label: "badge-a", x: 250, y: 10, w: 40, h: 16 }),
    ]));
    const scroller = elOf(1), row = elOf(2), title = elOf(3), badgeA = elOf(20);
    resetCssWrites(scroller, row, title, badgeA);

    // Same batch adds unrelated node 21 while scroller only moves y 0 -> -24.
    const addWire = tree(false, [
      node(0, "Region", { kids: [1, 20, 21] }),
      node(1, "Group", { label: "scroller", x: 0, y: -24, w: 300, h: 400, kids: [2] }),
      node(21, "Text", { label: "badge-b", x: 250, y: 30, w: 40, h: 16 }),
    ]);
    send(addWire);
    assert.equal(pendingCount(), 1);
    assert.equal(scroller.cssTextWrites + row.cssTextWrites + title.cssTextWrites, 0, "add must not break scroller debounce");
    assert.equal(elOf(21).cssTextWrites, 1);
    assert.equal(viewportTop(elOf(21)), "30");
    assert.equal(root().dataset.treeLen, String(addWire.length));

    advanceBy(100);
    // Same batch removes unrelated node 20 while scroller moves y -24 -> -48.
    const remWire = tree(false, [
      node(0, "Region", { kids: [1, 21] }),
      node(1, "Group", { label: "scroller", x: 0, y: -48, w: 300, h: 400, kids: [2] }),
    ]);
    send(remWire);
    assert.equal(elOf(20), null);
    assert.equal(badgeA.parentNode, null);
    assert.equal(pendingCount(), 1);
    assert.equal(scroller.cssTextWrites + row.cssTextWrites + title.cssTextWrites, 0, "remove must not break scroller debounce");
    assert.equal(root().dataset.treeLen, String(remWire.length));

    advanceBy(249);
    assert.equal(scroller.cssTextWrites + row.cssTextWrites + title.cssTextWrites, 0, "still debounced at +249ms");
    advanceBy(1);
    assert.equal(pendingCount(), 0);
    assert.equal(scroller.cssTextWrites, 1);
    assert.equal(row.cssTextWrites, 0, "child not rewritten");
    assert.equal(title.cssTextWrites, 0, "grandchild not rewritten");
    assert.equal(viewportTop(scroller), "-48");
    assert.equal(viewportTop(row), "-28");
    assert.equal(viewportTop(title), "-22");
    assert.equal(elOf(21).cssTextWrites, 1);
  });
});

if (failures) {
  console.error(`${failures} a11y bridge test(s) failed`);
  process.exit(1);
}
console.log("=== ALL A11Y BRIDGE TESTS PASSED ===");
// (no pending geometry timer keeps the process alive)
process.exit(0);

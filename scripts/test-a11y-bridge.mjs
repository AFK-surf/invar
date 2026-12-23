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

class FakeElement {
  constructor(tag) {
    this.tagName = tag.toUpperCase();
    this.children = [];
    this.parentNode = null;
    this.attrs = new Map();
    this.dataset = {};
    this.style = { cssText: "" };
    this.listeners = new Map();
    this.textContent = "";
    this.tabIndex = -1;
    this.disabled = false;
    this.id = "";
  }
  get isConnected() {
    let n = this;
    while (n.parentNode) n = n.parentNode;
    return n === doc.documentElement;
  }
  setAttribute(k, v) { this.attrs.set(k, String(v)); }
  getAttribute(k) { return this.attrs.has(k) ? this.attrs.get(k) : null; }
  removeAttribute(k) { this.attrs.delete(k); }
  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(fn);
  }
  detach(child) {
    const i = this.children.indexOf(child);
    if (i >= 0) this.children.splice(i, 1);
    child.parentNode = null;
  }
  appendChild(child) { return this.insertBefore(child, null); }
  insertBefore(child, ref) {
    if (child.parentNode) child.parentNode.detach(child);
    const i = ref ? this.children.indexOf(ref) : -1;
    if (i >= 0) this.children.splice(i, 0, child);
    else this.children.push(child);
    child.parentNode = this;
    return child;
  }
  removeChild(child) { this.detach(child); return child; }
  contains(other) {
    for (let n = other; n; n = n.parentNode) if (n === this) return true;
    return false;
  }
  focus() { doc.activeElement = this; }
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
const tree = (full, nodes) => [`T${US}${full ? 1 : 0}${US}0`, ...nodes].join("\n") + "\n";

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
  const left = (el) => /left:([-\d.]+)px/.exec(el.style.cssText)[1];
  const top = (el) => /top:([-\d.]+)px/.exec(el.style.cssText)[1];
  send(tree(true, [
    node(0, "Region", { kids: [1] }),
    node(1, "Group", { label: "card", x: 10, y: 20, w: 100, h: 100, kids: [2] }),
    node(2, "Button", { label: "inner", x: 5, y: 6, w: 20, h: 20, kids: [3] }),
    node(3, "Text", { label: "deep", x: 1, y: 1, w: 5, h: 5 }),
  ]));
  assert.equal(left(elOf(2)), "15");
  assert.equal(top(elOf(2)), "26");
  // the parent alone is told (new label + new place): children keep their relative place
  send(tree(false, [node(1, "Group", { label: "card moved", x: 110, y: 220, w: 100, h: 100, kids: [2] })]));
  assert.equal(left(elOf(1)), "110");
  assert.equal(left(elOf(2)), "115", "child placed again at once");
  assert.equal(top(elOf(2)), "226");
  assert.equal(left(elOf(3)), "116", "grandchild placed again at once");
  assert.equal(top(elOf(3)), "227");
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

if (failures) {
  console.error(`${failures} a11y bridge test(s) failed`);
  process.exit(1);
}
console.log("=== ALL A11Y BRIDGE TESTS PASSED ===");
// (no pending geometry timer keeps the process alive)
process.exit(0);

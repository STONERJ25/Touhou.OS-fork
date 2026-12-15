/*
 * dom_prelude.h: the JavaScript half of the DOM binding of Kyouko's browser (the C half is domapi.c, the host script.c).
 *
 * Written from the WHATWG DOM standard (events and their dispatch with capture, target and bubble phases, once/passive
 * listeners, the Node/Element/Document interfaces and the ParentNode/ChildNode mixins, DOMTokenList) and the WHATWG HTML
 * standard (event handler attributes and their scope, the form controls' IDL attributes, Window, timers, the animation
 * frame callbacks, Location's read side, Navigator), as far as docs/BROWSER.md "Scripts" says. Interfaces are classes whose
 * prototypes the wrappers of nodes get from C (setProtos); their methods call the natives N.* with explicit nodes.
 *
 * The text is stringified from the macro argument below (as in user/bin/kappabox/js_prelude.h), so the code in it has no //
 * comments, no regular expression literals (new RegExp with a string instead), no apostrophes or backticks outside string
 * literals, no "??" and no line that starts with "#". String literals are kept byte for byte.
 *
 * The host evaluates the text (a function expression) and calls it with the natives; it returns the object through which
 * the browser reaches the page: mouse, key, event (dispatch a trusted event, false when a handler called preventDefault),
 * timer (run a timer callback by id) and lifecycle (1 DOMContentLoaded, 2 load).
 */
#ifndef BROWSER_DOM_PRELUDE_H
#define BROWSER_DOM_PRELUDE_H

#define BR_JS_SOURCE(...) #__VA_ARGS__

static const char br_dom_prelude[] = BR_JS_SOURCE(
(function (N) {
"use strict";
var G = globalThis;
var WS = new RegExp("[ \\t\\n\\f\\r]+");
var LISTENERS = new WeakMap(), HANDLERS = new WeakMap(), TOKENS = new WeakMap(), STYLES = new WeakMap(), DATASETS = new WeakMap();
var READY = "loading";

function expose(name, value) { Object.defineProperty(G, name, { value: value, writable: true, configurable: true, enumerable: false }); }
function def(C, props) {
  var P = C.prototype;
  Object.keys(props).forEach(function (k) {
    var v = props[k];
    Object.defineProperty(P, k, { get: v[0], set: v[1], enumerable: true, configurable: true });
  });
}
function str(v) { return v === null || v === undefined ? "" : String(v); }

var DOM_CODES = { IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4, InvalidCharacterError: 5, NotFoundError: 8, NotSupportedError: 9,
  InvalidStateError: 11, SyntaxError: 12, InvalidAccessError: 15, SecurityError: 18, NetworkError: 19, AbortError: 20, QuotaExceededError: 22,
  TimeoutError: 23, DataCloneError: 25 };
class DOMException extends Error {
  constructor(message, name) { super(message === undefined ? "" : String(message)); this.name = name === undefined ? "Error" : String(name); }
  get code() { return DOM_CODES[this.name] || 0; }
}
/* the natives that fail with a DOM error say its name first ("HierarchyRequestError: ..."): such errors become DOMExceptions */
var DOM_ERR = new RegExp("^(HierarchyRequestError|NotFoundError|InvalidCharacterError|QuotaExceededError|SecurityError|SyntaxError|InvalidAccessError): ");
["insert", "remove", "setAttr", "create", "createNS", "storage", "pushState", "navigate", "wsOpen", "wsClose"].forEach(function (k) {
  var f = N[k];
  N[k] = function (a, b, c, d) {
    try { return f(a, b, c, d); }
    catch (e) {
      var m = e instanceof Error && !(e instanceof DOMException) ? DOM_ERR.exec(e.message) : null;
      throw m ? new DOMException(e.message.slice(m[0].length), m[1]) : e;
    }
  };
});

/* ================================================================ events */

class Event {
  constructor(type, init) {
    if (arguments.length < 1) throw new TypeError("Event: a type is needed");
    init = init || {};
    this.type = String(type);
    this.bubbles = !!init.bubbles;
    this.cancelable = !!init.cancelable;
    this.composed = !!init.composed;
    this.defaultPrevented = false;
    this.isTrusted = false;
    this.target = null;
    this.currentTarget = null;
    this.eventPhase = 0;
    this.timeStamp = N.now();
    this._stop = false;
    this._stopNow = false;
    this._passive = false;
    this._path = [];
  }
  preventDefault() { if (this.cancelable && !this._passive) this.defaultPrevented = true; }
  stopPropagation() { this._stop = true; }
  stopImmediatePropagation() { this._stop = true; this._stopNow = true; }
  composedPath() { return this._path.slice(); }
  get srcElement() { return this.target; }
  get returnValue() { return !this.defaultPrevented; }
  set returnValue(v) { if (!v) this.preventDefault(); }
  get cancelBubble() { return this._stop; }
  set cancelBubble(v) { if (v) this._stop = true; }
  initEvent(type, bubbles, cancelable) { this.type = String(type); this.bubbles = !!bubbles; this.cancelable = !!cancelable; }
}
Event.NONE = 0; Event.CAPTURING_PHASE = 1; Event.AT_TARGET = 2; Event.BUBBLING_PHASE = 3;

function mods(ev, init) {
  ev.ctrlKey = !!init.ctrlKey; ev.shiftKey = !!init.shiftKey; ev.altKey = !!init.altKey; ev.metaKey = !!init.metaKey;
}
function modState(ev, k) { return k === "Shift" ? ev.shiftKey : k === "Control" ? ev.ctrlKey : k === "Alt" ? ev.altKey : k === "Meta" ? ev.metaKey : false; }

class UIEvent extends Event {
  constructor(type, init) { super(type, init); init = init || {}; this.view = init.view || null; this.detail = init.detail | 0; }
}
class MouseEvent extends UIEvent {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.clientX = +init.clientX || 0; this.clientY = +init.clientY || 0;
    this.screenX = +init.screenX || 0; this.screenY = +init.screenY || 0;
    this.button = init.button | 0; this.buttons = init.buttons | 0;
    this.relatedTarget = init.relatedTarget || null;
    mods(this, init);
  }
  get pageX() { return this.clientX + N.view()[2]; }
  get pageY() { return this.clientY + N.view()[3]; }
  get x() { return this.clientX; }
  get y() { return this.clientY; }
  get offsetX() { var r = this.target instanceof Element ? N.rect(this.target) : null; return r ? this.clientX - r[0] : this.clientX; }
  get offsetY() { var r = this.target instanceof Element ? N.rect(this.target) : null; return r ? this.clientY - r[1] : this.clientY; }
  get which() { return this.button + 1; }
  getModifierState(k) { return modState(this, k); }
}
class KeyboardEvent extends UIEvent {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.key = init.key === undefined ? "" : String(init.key);
    this.code = init.code === undefined ? "" : String(init.code);
    this.keyCode = init.keyCode | 0;
    this.charCode = init.charCode | 0;
    this.repeat = !!init.repeat;
    this.location = init.location | 0;
    this.isComposing = false;
    mods(this, init);
  }
  get which() { return this.keyCode; }
  getModifierState(k) { return modState(this, k); }
}
class FocusEvent extends UIEvent {
  constructor(type, init) { super(type, init); this.relatedTarget = (init && init.relatedTarget) || null; }
}
class InputEvent extends UIEvent {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.data = init.data === undefined ? null : init.data;
    this.inputType = init.inputType === undefined ? "" : String(init.inputType);
    this.isComposing = false;
  }
}
class CustomEvent extends Event {
  constructor(type, init) { super(type, init); this.detail = init && init.detail !== undefined ? init.detail : null; }
  initCustomEvent(type, bubbles, cancelable, detail) { this.initEvent(type, bubbles, cancelable); this.detail = detail; }
}
class SubmitEvent extends Event {
  constructor(type, init) { super(type, init); this.submitter = (init && init.submitter) || null; }
}

function captureOf(options) { return typeof options === "boolean" ? options : !!(options && options.capture); }

class EventTarget {
  addEventListener(type, callback, options) {
    if (callback === null || callback === undefined) return;
    var target = this === undefined || this === null ? G : this;
    var capture = captureOf(options), obj = options !== null && typeof options === "object";
    var map = LISTENERS.get(target);
    if (!map) { map = Object.create(null); LISTENERS.set(target, map); }
    type = String(type);
    var list = map[type] || (map[type] = []);
    for (var i = 0; i < list.length; i++) if (list[i].cb === callback && list[i].capture === capture) return;
    list.push({ cb: callback, capture: capture, once: obj && !!options.once, passive: obj && !!options.passive, removed: false });
  }
  removeEventListener(type, callback, options) {
    var target = this === undefined || this === null ? G : this;
    var map = LISTENERS.get(target);
    var list = map ? map[String(type)] : null;
    if (!list) return;
    var capture = captureOf(options);
    for (var i = 0; i < list.length; i++)
      if (list[i].cb === callback && list[i].capture === capture) { list[i].removed = true; list.splice(i, 1); return; }
  }
  dispatchEvent(ev) {
    if (!(ev instanceof Event)) throw new TypeError("dispatchEvent: the argument is not an Event");
    return dispatch(this === undefined || this === null ? G : this, ev);
  }
}

/* the parent in the event path: the tree, then the document, then the window (load stops at the document) */
function parentFor(node, ev) {
  if (node === G) return null;
  if (node instanceof Document) return ev.type === "load" ? null : G;
  if (node instanceof Node) return N.parent(node);
  return null;
}

function dispatch(target, ev) {
  ev.target = target;
  ev._stop = false;
  ev._stopNow = false;
  var path = [];
  for (var n = target; n; n = parentFor(n, ev)) path.push(n);
  ev._path = path;
  for (var i = path.length - 1; i > 0 && !ev._stop; i--) invoke(path[i], ev, 1);
  if (!ev._stop) invoke(path[0], ev, 2);
  if (ev.bubbles) for (var j = 1; j < path.length && !ev._stop; j++) invoke(path[j], ev, 3);
  ev.eventPhase = 0;
  ev.currentTarget = null;
  return !ev.defaultPrevented;
}

function invoke(node, ev, phase) {
  ev.currentTarget = node;
  ev.eventPhase = phase;
  var map = LISTENERS.get(node), list = map ? map[ev.type] : null;
  if (phase !== 3 && list) callList(node, ev, list, true);
  if (phase !== 1 && !ev._stopNow) {
    callHandler(node, ev);
    if (list && !ev._stopNow) callList(node, ev, list, false);
  }
}

function callList(node, ev, list, capture) {
  list = list.slice();
  for (var i = 0; i < list.length; i++) {
    var l = list[i];
    if (l.removed || l.capture !== capture) continue;
    if (l.once) EventTarget.prototype.removeEventListener.call(node, ev.type, l.cb, l.capture);
    ev._passive = l.passive;
    try {
      if (typeof l.cb === "function") l.cb.call(node, ev);
      else if (l.cb && typeof l.cb.handleEvent === "function") l.cb.handleEvent(ev);
    } catch (e) { N.reportError(e); }
    ev._passive = false;
    if (ev._stopNow) break;
  }
}

/* event handler attributes: onclick="..." is compiled once (per text) with the element, its form and the document in scope */
function compileHandler(src) {
  return new Function("event", "with (this && this.ownerDocument ? this.ownerDocument : {}) with (this && this.form ? this.form : {}) with (this || {}) {\n" + src + "\n}");
}

function handlerOf(node, type) {
  var own;
  try { own = node["on" + type]; } catch (e) { own = undefined; }
  if (typeof own === "function") return own;
  var el = node === G ? (type === "load" ? N.body() : null) : node;
  if (!(el instanceof Element)) return null;
  var src = N.attr(el, "on" + type);
  if (src === null) return null;
  var cache = HANDLERS.get(el);
  if (!cache) { cache = Object.create(null); HANDLERS.set(el, cache); }
  var hit = cache[type];
  if (hit && hit.src === src) return hit.fn;
  var fn = null;
  try { fn = compileHandler(src); } catch (e) { N.reportError(e); }
  cache[type] = { src: src, fn: fn };
  return fn;
}

function callHandler(node, ev) {
  var fn = handlerOf(node, ev.type);
  if (typeof fn !== "function") return;
  var r;
  try { r = fn.call(node, ev); } catch (e) { N.reportError(e); return; }
  if (r === false) ev.preventDefault();
}

function fire(target, type, bubbles, cancelable) { return dispatch(target, new Event(type, { bubbles: bubbles, cancelable: cancelable })); }

/* ================================================================ nodes */

function illegal() { throw new TypeError("Illegal constructor"); }

class Node extends EventTarget { constructor() { super(); illegal(); } }
class CharacterData extends Node { constructor() { super(); } }
class Text extends CharacterData { constructor(data) { return N.createText(data === undefined ? "" : String(data)); } }
class Comment extends CharacterData { constructor(data) { return N.createComment(data === undefined ? "" : String(data)); } }
class DocumentType extends Node { constructor() { super(); } }
class DocumentFragment extends Node { constructor() { return N.createFragment(); } }
class Document extends Node { constructor() { super(); } }
class Element extends Node { constructor() { super(); } }
class HTMLElement extends Element { constructor() { super(); } }
class HTMLInputElement extends HTMLElement { constructor() { super(); } }
class HTMLTextAreaElement extends HTMLElement { constructor() { super(); } }
class HTMLSelectElement extends HTMLElement { constructor() { super(); } }
class HTMLOptionElement extends HTMLElement { constructor() { super(); } }
class HTMLFormElement extends HTMLElement { constructor() { super(); } }
class HTMLAnchorElement extends HTMLElement { constructor() { super(); } }
class HTMLImageElement extends HTMLElement { constructor() { super(); } }
class HTMLButtonElement extends HTMLElement { constructor() { super(); } }
class HTMLScriptElement extends HTMLElement { constructor() { super(); } }
class HTMLLabelElement extends HTMLElement { constructor() { super(); } }

N.setProtos([Node.prototype, Document.prototype, DocumentType.prototype, Text.prototype, Comment.prototype, DocumentFragment.prototype,
  Element.prototype, HTMLElement.prototype, HTMLInputElement.prototype, HTMLTextAreaElement.prototype, HTMLSelectElement.prototype,
  HTMLOptionElement.prototype, HTMLFormElement.prototype, HTMLAnchorElement.prototype, HTMLImageElement.prototype,
  HTMLButtonElement.prototype, HTMLScriptElement.prototype, HTMLLabelElement.prototype]);

var DOCUMENT = N.document();

class NodeList extends Array {
  static get [Symbol.species]() { return Array; }
  item(i) { i = i >>> 0; return i < this.length ? this[i] : null; }
}
class HTMLCollection extends Array {
  static get [Symbol.species]() { return Array; }
  item(i) { i = i >>> 0; return i < this.length ? this[i] : null; }
  namedItem(name) { name = String(name); for (var i = 0; i < this.length; i++) if (this[i].id === name || N.attr(this[i], "name") === name) return this[i]; return null; }
}
function toList(a) { return Object.setPrototypeOf(a, NodeList.prototype); }
function toColl(a) {
  Object.setPrototypeOf(a, HTMLCollection.prototype);
  for (var i = 0; i < a.length; i++) {
    var keys = [N.attr(a[i], "id"), N.attr(a[i], "name")];
    for (var k = 0; k < 2; k++) {
      var key = keys[k];
      if (key && !(key in a) && String(key >>> 0) !== key) Object.defineProperty(a, key, { value: a[i], configurable: true, enumerable: false, writable: true });
    }
  }
  return a;
}

/* strings and nodes as one node (a fragment when there are several), the ParentNode and ChildNode convenience methods */
function toNode(args) {
  if (args.length === 1 && args[0] instanceof Node) return args[0];
  var f = N.createFragment();
  for (var i = 0; i < args.length; i++) N.insert(f, args[i] instanceof Node ? args[i] : N.createText(String(args[i])), null);
  return f;
}

/* scripts made by scripts (createElement("script")): when one is inserted into the document it is prepared (HTML 4.12.1.1): inline
 * text runs at once, a src is fetched and runs when it arrives (as an async script), then load or error. Script elements made by
 * the parser or by innerHTML are not in DYN and never run this way. */
var DYN = new WeakSet(), STARTED = new WeakSet(), DYN_COUNT = 0;
var JS_TYPES = ["", "text/javascript", "application/javascript", "text/ecmascript", "application/ecmascript", "module"];
function ins(parent, child, ref) {
  var moved = DYN_COUNT && child instanceof DocumentFragment ? N.kids(child) : null;
  var r = N.insert(parent, child, ref);
  if (DYN_COUNT) { if (moved) moved.forEach(prepareIn); else prepareIn(child); }
  return r;
}
function prepareIn(n) {
  if (!(n instanceof Element)) return;
  if (N.name(n) === "script") { if (DYN.has(n)) prepareScript(n); return; }
  if (N.first(n)) N.queryAll(n, "script").forEach(function (s) { if (DYN.has(s)) prepareScript(s); });
}
function prepareScript(s) {
  if (STARTED.has(s) || !N.connected(s)) return;
  var type = str(N.attr(s, "type")).trim().toLowerCase(), src = N.attr(s, "src");
  if (JS_TYPES.indexOf(type) < 0 || (src === null && N.text(s) === "")) return;
  STARTED.add(s);
  if (type === "module") {
    var murl = src === null ? null : N.resolve(src);
    if ((src !== null && murl === null) || !N.moduleScript(s, murl, murl === null ? N.text(s) : null)) addTimer(function () { fire(s, "error", false, false); }, 0, [], false);
    return;
  }
  if (src !== null) {
    var url = N.resolve(src);
    if (url === null || !N.fetchScript(s, url)) addTimer(function () { fire(s, "error", false, false); }, 0, [], false);
    return;
  }
  N.runScript(s, N.text(s));
}
function nodeName(n) {
  var t = N.type(n);
  if (t === 1) return N.ns(n) === 0 ? N.name(n).toUpperCase() : N.name(n);
  return N.name(n);
}
function isData(t) { return t === 3 || t === 4 || t === 7 || t === 8; }

def(Node, {
  nodeType: [function () { return N.type(this); }],
  nodeName: [function () { return nodeName(this); }],
  nodeValue: [function () { return isData(N.type(this)) ? N.data(this) : null; },
              function (v) { if (isData(N.type(this))) N.setData(this, str(v)); }],
  textContent: [function () { var t = N.type(this); if (t === 9 || t === 10) return null; return t === 1 || t === 11 ? N.text(this) : N.data(this); },
                function (v) { var t = N.type(this); if (t === 9 || t === 10) return; if (t === 1 || t === 11) N.setText(this, str(v)); else N.setData(this, str(v)); }],
  parentNode: [function () { return N.parent(this); }],
  parentElement: [function () { var p = N.parent(this); return p && N.type(p) === 1 ? p : null; }],
  childNodes: [function () { return toList(N.kids(this)); }],
  firstChild: [function () { return N.first(this); }],
  lastChild: [function () { return N.last(this); }],
  nextSibling: [function () { return N.next(this); }],
  previousSibling: [function () { return N.prev(this); }],
  ownerDocument: [function () { return N.type(this) === 9 ? null : DOCUMENT; }],
  isConnected: [function () { return N.connected(this); }],
  baseURI: [function () { return N.info()[3]; }]
});
Object.assign(Node.prototype, {
  appendChild: function (c) { return ins(this, c, null); },
  insertBefore: function (c, ref) { return ins(this, c, ref === undefined ? null : ref); },
  removeChild: function (c) { return N.remove(this, c); },
  replaceChild: function (nc, oc) {
    if (!(oc instanceof Node) || N.parent(oc) !== this) throw new DOMException("the node to be replaced is not a child of this node", "NotFoundError");
    if (nc === oc) return oc;
    var ref = N.next(oc);
    if (ref === nc) ref = N.next(nc);
    N.remove(this, oc);
    ins(this, nc, ref);
    return oc;
  },
  cloneNode: function (deep) { return N.clone(this, !!deep); },
  contains: function (o) { return o instanceof Node ? N.contains(this, o) : false; },
  hasChildNodes: function () { return N.first(this) !== null; },
  getRootNode: function () { var n = this, p; while ((p = N.parent(n))) n = p; return n; },
  isSameNode: function (o) { return this === o; },
  isEqualNode: function (o) {
    if (!(o instanceof Node) || N.type(o) !== N.type(this)) return false;
    var t = N.type(this);
    if (t === 1) return N.html(this, true) === N.html(o, true);
    return N.data(this) === N.data(o);
  },
  compareDocumentPosition: function (o) {
    if (o === this) return 0;
    if (N.contains(this, o)) return 20;
    if (N.contains(o, this)) return 10;
    if (this.getRootNode() !== o.getRootNode()) return 33;
    return N.compare(this, o) < 0 ? 4 : 2;
  },
  normalize: function () {
    var k = N.first(this);
    while (k) {
      var next = N.next(k);
      if (N.type(k) === 3) {
        while (next && N.type(next) === 3) { N.setData(k, N.data(k) + N.data(next)); var after = N.next(next); N.remove(this, next); next = after; }
        if (N.data(k) === "") N.remove(this, k);
      } else if (N.type(k) === 1) Node.prototype.normalize.call(k);
      k = next;
    }
  },
  append: function () { ins(this, toNode(arguments), null); },
  prepend: function () { ins(this, toNode(arguments), N.first(this)); },
  replaceChildren: function () { var n = toNode(arguments); var k; while ((k = N.first(this))) N.remove(this, k); ins(this, n, null); },
  before: function () { var p = N.parent(this); if (p) ins(p, toNode(arguments), this); },
  after: function () { var p = N.parent(this); if (p) ins(p, toNode(arguments), N.next(this)); },
  remove: function () { var p = N.parent(this); if (p) N.remove(p, this); },
  replaceWith: function () {
    var p = N.parent(this);
    if (!p) return;
    var n = toNode(arguments), next = N.next(this);
    N.remove(p, this);
    ins(p, n, next && N.parent(next) === p ? next : null);
  },
  querySelector: function (s) { return N.query(this, String(s)); },
  querySelectorAll: function (s) { return toList(N.queryAll(this, String(s))); },
  getElementsByTagName: function (t) { return toColl(N.byTag(this, String(t))); },
  getElementsByClassName: function (c) { return toColl(N.byClass(this, String(c))); }
});
Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8; Node.DOCUMENT_NODE = 9; Node.DOCUMENT_FRAGMENT_NODE = 11; Node.DOCUMENT_TYPE_NODE = 10;
Node.DOCUMENT_POSITION_PRECEDING = 2; Node.DOCUMENT_POSITION_FOLLOWING = 4; Node.DOCUMENT_POSITION_CONTAINS = 8; Node.DOCUMENT_POSITION_CONTAINED_BY = 16;

def(CharacterData, {
  data: [function () { return N.data(this); }, function (v) { N.setData(this, str(v)); }],
  length: [function () { return N.data(this).length; }]
});
Object.assign(CharacterData.prototype, {
  appendData: function (s) { N.setData(this, N.data(this) + String(s)); },
  substringData: function (o, n) { return N.data(this).substr(o, n); }
});
def(Text, { wholeText: [function () { return N.data(this); }] });
def(DocumentFragment, {
  children: [function () { return toColl(N.ekids(this)); }],
  firstElementChild: [function () { var k = N.ekids(this); return k.length ? k[0] : null; }],
  childElementCount: [function () { return N.ekids(this).length; }]
});
DocumentFragment.prototype.getElementById = function (id) { return N.query(this, "[id=\"" + cssString(id) + "\"]"); };
def(DocumentType, { name: [function () { return N.name(this); }] });

/* ================================================================ elements */

class DOMTokenList {
  constructor(el, attr) { this._el = el; this._attr = attr; }
  _get() {
    var v = N.attr(this._el, this._attr), out = [];
    if (v) v.split(WS).forEach(function (t) { if (t !== "" && out.indexOf(t) < 0) out.push(t); });
    return out;
  }
  _set(l) { N.setAttr(this._el, this._attr, l.join(" ")); }
  get length() { return this._get().length; }
  get value() { return str(N.attr(this._el, this._attr)); }
  set value(v) { N.setAttr(this._el, this._attr, String(v)); }
  item(i) { var l = this._get(); i = i >>> 0; return i < l.length ? l[i] : null; }
  contains(t) { return this._get().indexOf(String(t)) >= 0; }
  add() { var l = this._get(); for (var i = 0; i < arguments.length; i++) { var t = token(arguments[i]); if (l.indexOf(t) < 0) l.push(t); } this._set(l); }
  remove() {
    var rm = [];
    for (var i = 0; i < arguments.length; i++) rm.push(token(arguments[i]));
    if (N.attr(this._el, this._attr) === null) return;
    this._set(this._get().filter(function (t) { return rm.indexOf(t) < 0; }));
  }
  toggle(t, force) {
    t = token(t);
    var l = this._get(), has = l.indexOf(t) >= 0;
    if (has && force !== true) { this._set(l.filter(function (x) { return x !== t; })); return false; }
    if (!has && force !== false) { l.push(t); this._set(l); return true; }
    return has;
  }
  replace(a, b) {
    a = token(a); b = token(b);
    var l = this._get(), i = l.indexOf(a);
    if (i < 0) return false;
    l[i] = b;
    this._set(l.filter(function (x, j) { return l.indexOf(x) === j; }));
    return true;
  }
  supports() { return true; }
  forEach(cb, thisArg) { var l = this._get(), self = this; l.forEach(function (v, i) { cb.call(thisArg, v, i, self); }); }
  keys() { return this._get().keys(); }
  values() { return this._get().values(); }
  entries() { return this._get().entries(); }
  toString() { return this.value; }
  [Symbol.iterator]() { return this._get()[Symbol.iterator](); }
}
function token(t) {
  t = String(t);
  if (t === "") throw new DOMException("a token must not be empty", "SyntaxError");
  if (WS.test(t)) throw new DOMException("a token must not contain white space", "InvalidCharacterError");
  return t;
}

/* camelCase (backgroundColor, cssFloat, webkitTransform) to the CSS property name */
function cssName(k) {
  if (k === "cssFloat") return "float";
  if (k.indexOf("-") >= 0) return k;
  var s = "";
  for (var i = 0; i < k.length; i++) { var c = k.charAt(i); s += c >= "A" && c <= "Z" ? "-" + c.toLowerCase() : c; }
  if (s.slice(0, 7) === "webkit-" || s.slice(0, 4) === "moz-" || s.slice(0, 3) === "ms-") s = "-" + s;
  return s;
}
function dataName(k) { var s = ""; for (var i = 0; i < k.length; i++) { var c = k.charAt(i); s += c >= "A" && c <= "Z" ? "-" + c.toLowerCase() : c; } return "data-" + s; }
function camel(s) { var o = ""; for (var i = 0; i < s.length; i++) { var c = s.charAt(i); if (c === "-" && i + 1 < s.length) { o += s.charAt(++i).toUpperCase(); } else o += c; } return o; }
function cssString(s) { return String(s).split("\\").join("\\\\").split("\"").join("\\\""); }

/* element.style: a CSSStyleDeclaration over the style attribute (the engine keeps the declarations) */
function styleOf(el) {
  var s = STYLES.get(el);
  if (s) return s;
  var methods = {
    getPropertyValue: function (n) { return N.styleGet(el, String(n)); },
    setProperty: function (n, v, prio) { N.styleSet(el, String(n), v === null || v === undefined ? null : String(v), String(prio) === "important"); },
    removeProperty: function (n) { var old = N.styleGet(el, String(n)); N.styleSet(el, String(n), null, false); return old; },
    getPropertyPriority: function () { return ""; },
    item: function (i) { var d = declarations(el); return i >= 0 && i < d.length ? d[i] : ""; }
  };
  s = new Proxy(methods, {
    get: function (t, k) {
      if (typeof k !== "string") return undefined;
      if (Object.prototype.hasOwnProperty.call(methods, k)) return methods[k];
      if (k === "cssText") return str(N.attr(el, "style"));
      if (k === "length") return declarations(el).length;
      if (k === "parentRule") return null;
      return N.styleGet(el, cssName(k));
    },
    set: function (t, k, v) {
      if (typeof k !== "string") return true;
      if (k === "cssText") { N.setAttr(el, "style", str(v)); return true; }
      N.styleSet(el, cssName(k), v === null || v === undefined ? null : String(v), false);
      return true;
    },
    has: function (t, k) { return typeof k === "string"; }
  });
  STYLES.set(el, s);
  return s;
}
function declarations(el) {
  var css = N.attr(el, "style"), out = [];
  if (css) css.split(";").forEach(function (d) { var i = d.indexOf(":"); if (i > 0) out.push(d.slice(0, i).trim().toLowerCase()); });
  return out;
}

function datasetOf(el) {
  var d = DATASETS.get(el);
  if (d) return d;
  d = new Proxy({}, {
    get: function (t, k) { if (typeof k !== "string") return undefined; var v = N.attr(el, dataName(k)); return v === null ? undefined : v; },
    set: function (t, k, v) { if (typeof k === "string") N.setAttr(el, dataName(k), String(v)); return true; },
    has: function (t, k) { return typeof k === "string" && N.attr(el, dataName(k)) !== null; },
    deleteProperty: function (t, k) { if (typeof k === "string") N.rmAttr(el, dataName(k)); return true; },
    ownKeys: function () { return N.attrs(el).filter(function (a) { return a[0].slice(0, 5) === "data-"; }).map(function (a) { return camel(a[0].slice(5)); }); },
    getOwnPropertyDescriptor: function (t, k) {
      if (typeof k !== "string") return undefined;
      var v = N.attr(el, dataName(k));
      return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
    }
  });
  DATASETS.set(el, d);
  return d;
}

class DOMRect {
  constructor(x, y, w, h) { this.x = +x || 0; this.y = +y || 0; this.width = +w || 0; this.height = +h || 0; }
  get left() { return Math.min(this.x, this.x + this.width); }
  get top() { return Math.min(this.y, this.y + this.height); }
  get right() { return Math.max(this.x, this.x + this.width); }
  get bottom() { return Math.max(this.y, this.y + this.height); }
  toJSON() { return { x: this.x, y: this.y, width: this.width, height: this.height, top: this.top, left: this.left, right: this.right, bottom: this.bottom }; }
}

function insertAdjacent(el, pos, node) {
  pos = String(pos).toLowerCase();
  var p;
  if (pos === "beforebegin") { p = N.parent(el); if (p) ins(p, node, el); else return null; }
  else if (pos === "afterbegin") ins(el, node, N.first(el));
  else if (pos === "beforeend") ins(el, node, null);
  else if (pos === "afterend") { p = N.parent(el); if (p) ins(p, node, N.next(el)); else return null; }
  else throw new DOMException("insertAdjacent: \"" + pos + "\" is not a position", "SyntaxError");
  return node;
}
function fragmentOf(contextEl, html) {
  var tmp = N.create(contextEl && N.type(contextEl) === 1 && N.ns(contextEl) === 0 ? N.name(contextEl) : "div");
  N.setHtml(tmp, String(html));
  var f = N.createFragment(), k;
  while ((k = N.first(tmp))) N.insert(f, k, null);
  return f;
}
function isRoot(el) { return el === N.ekids(DOCUMENT)[0]; }
function isScrollRoot(el) { return isRoot(el) || el === N.body(); }
function rectOf(el) { var r = N.rect(el); return r ? r : [0, 0, 0, 0]; }

def(Element, {
  tagName: [function () { return nodeName(this); }],
  localName: [function () { return N.name(this); }],
  namespaceURI: [function () { return ["http://www.w3.org/1999/xhtml", "http://www.w3.org/2000/svg", "http://www.w3.org/1998/Math/MathML", null][N.ns(this)]; }],
  id: [function () { return str(N.attr(this, "id")); }, function (v) { N.setAttr(this, "id", String(v)); }],
  className: [function () { return str(N.attr(this, "class")); }, function (v) { N.setAttr(this, "class", String(v)); }],
  classList: [function () { var t = TOKENS.get(this); if (!t) { t = new DOMTokenList(this, "class"); TOKENS.set(this, t); } return t; },
              function (v) { N.setAttr(this, "class", String(v)); }],
  attributes: [function () { return N.attrs(this).map(function (a) { return { name: a[0], localName: a[0], value: a[1], specified: true }; }); }],
  children: [function () { return toColl(N.ekids(this)); }],
  childElementCount: [function () { return N.ekids(this).length; }],
  firstElementChild: [function () { var k = N.ekids(this); return k.length ? k[0] : null; }],
  lastElementChild: [function () { var k = N.ekids(this); return k.length ? k[k.length - 1] : null; }],
  nextElementSibling: [function () { var n = N.next(this); while (n && N.type(n) !== 1) n = N.next(n); return n; }],
  previousElementSibling: [function () { var n = N.prev(this); while (n && N.type(n) !== 1) n = N.prev(n); return n; }],
  innerHTML: [function () { return N.html(this, false); }, function (v) { N.setHtml(this, str(v)); }],
  outerHTML: [function () { return N.html(this, true); },
              function (v) { var p = N.parent(this); if (!p) return; N.insert(p, fragmentOf(p, str(v)), this); N.remove(p, this); }],
  slot: [function () { return str(N.attr(this, "slot")); }],
  scrollTop: [function () { if (isScrollRoot(this)) return N.view()[3]; var s = N.elScroll(this); return s ? s[1] : 0; },
              function (v) { if (isScrollRoot(this)) { N.scrollTo(N.view()[2], +v || 0); return; } var s = N.elScroll(this); if (s) N.setElScroll(this, s[0], +v || 0); }],
  scrollLeft: [function () { if (isScrollRoot(this)) return N.view()[2]; var s = N.elScroll(this); return s ? s[0] : 0; },
               function (v) { if (isScrollRoot(this)) { N.scrollTo(+v || 0, N.view()[3]); return; } var s = N.elScroll(this); if (s) N.setElScroll(this, +v || 0, s[1]); }],
  scrollWidth: [function () { if (isScrollRoot(this)) return N.view()[4]; var s = N.elScroll(this); return Math.round(rectOf(this)[2] + (s ? s[2] : 0)); }],
  scrollHeight: [function () { if (isScrollRoot(this)) return N.view()[5]; var s = N.elScroll(this); return Math.round(rectOf(this)[3] + (s ? s[3] : 0)); }],
  clientWidth: [function () { return isRoot(this) ? N.view()[0] : Math.round(rectOf(this)[2]); }],
  clientHeight: [function () { return isRoot(this) ? N.view()[1] : Math.round(rectOf(this)[3]); }],
  clientTop: [function () { return 0; }],
  clientLeft: [function () { return 0; }]
});
Object.assign(Element.prototype, {
  getAttribute: function (n) { return N.attr(this, String(n)); },
  setAttribute: function (n, v) { N.setAttr(this, String(n), String(v)); },
  removeAttribute: function (n) { N.rmAttr(this, String(n)); },
  hasAttribute: function (n) { return N.attr(this, String(n)) !== null; },
  hasAttributes: function () { return N.attrs(this).length > 0; },
  getAttributeNames: function () { return N.attrs(this).map(function (a) { return a[0]; }); },
  toggleAttribute: function (n, force) {
    n = String(n);
    var has = N.attr(this, n) !== null;
    if (has && force !== true) { N.rmAttr(this, n); return false; }
    if (!has && force !== false) { N.setAttr(this, n, ""); return true; }
    return has;
  },
  getAttributeNS: function (ns, n) { return N.attr(this, String(n)); },
  setAttributeNS: function (ns, n, v) { N.setAttr(this, String(n), String(v)); },
  removeAttributeNS: function (ns, n) { N.rmAttr(this, String(n)); },
  matches: function (s) { return N.matches(this, String(s), false); },
  closest: function (s) { return N.matches(this, String(s), true); },
  getBoundingClientRect: function () { var r = rectOf(this); return new DOMRect(r[0], r[1], r[2], r[3]); },
  getClientRects: function () { var r = N.rect(this); return r ? [new DOMRect(r[0], r[1], r[2], r[3])] : []; },
  scrollIntoView: function () { var r = N.rect(this); if (r) { var v = N.view(); N.scrollTo(v[2], v[3] + r[1]); } },
  scrollTo: function (x, y) { if (x && typeof x === "object") { y = x.top; x = x.left; } var s = N.elScroll(this); if (s) N.setElScroll(this, x === undefined ? s[0] : +x || 0, y === undefined ? s[1] : +y || 0); },
  scrollBy: function (x, y) { if (x && typeof x === "object") { y = x.top; x = x.left; } var s = N.elScroll(this); if (s) N.setElScroll(this, s[0] + (+x || 0), s[1] + (+y || 0)); },
  insertAdjacentHTML: function (pos, html) {
    pos = String(pos).toLowerCase();
    insertAdjacent(this, pos, fragmentOf(pos === "beforebegin" || pos === "afterend" ? N.parent(this) : this, html));
  },
  insertAdjacentElement: function (pos, el) { return insertAdjacent(this, pos, el); },
  insertAdjacentText: function (pos, t) { insertAdjacent(this, pos, N.createText(String(t))); }
});
Element.prototype.webkitMatchesSelector = Element.prototype.matches;
Element.prototype.scroll = Element.prototype.scrollTo;

function reflect(C, list) {
  var props = {};
  list.forEach(function (n) {
    var prop = typeof n === "string" ? n : n[0], attr = typeof n === "string" ? n.toLowerCase() : n[1];
    props[prop] = [function () { return str(N.attr(this, attr)); }, function (v) { N.setAttr(this, attr, String(v)); }];
  });
  def(C, props);
}
function reflectBool(C, list) {
  var props = {};
  list.forEach(function (n) {
    var prop = typeof n === "string" ? n : n[0], attr = typeof n === "string" ? n.toLowerCase() : n[1];
    props[prop] = [function () { return N.attr(this, attr) !== null; }, function (v) { if (v) N.setAttr(this, attr, ""); else N.rmAttr(this, attr); }];
  });
  def(C, props);
}
function reflectURL(C, list) {
  var props = {};
  list.forEach(function (attr) {
    props[attr] = [function () { var v = N.attr(this, attr); if (v === null) return ""; var r = N.resolve(v); return r === null ? v : r; },
                   function (v) { N.setAttr(this, attr, String(v)); }];
  });
  def(C, props);
}

reflect(HTMLElement, ["title", "lang", "dir", ["accessKey", "accesskey"]]);
reflectBool(HTMLElement, ["hidden"]);
def(HTMLElement, {
  innerText: [function () { return N.text(this); }, function (v) { N.setText(this, str(v)); }],
  outerText: [function () { return N.text(this); }],
  style: [function () { return styleOf(this); }, function (v) { N.setAttr(this, "style", str(v)); }],
  dataset: [function () { return datasetOf(this); }],
  content: [function () { return N.content(this); }],
  tabIndex: [function () { var v = parseInt(N.attr(this, "tabindex"), 10); return v === v ? v : focusableTag(this) ? 0 : -1; },
             function (v) { N.setAttr(this, "tabindex", String(v | 0)); }],
  offsetWidth: [function () { return Math.round(rectOf(this)[2]); }],
  offsetHeight: [function () { return Math.round(rectOf(this)[3]); }],
  offsetLeft: [function () { return Math.round(rectOf(this)[0] + N.view()[2]); }],
  offsetTop: [function () { return Math.round(rectOf(this)[1] + N.view()[3]); }],
  offsetParent: [function () { return N.rect(this) ? N.body() : null; }],
  isContentEditable: [function () { return false; }],
  contentEditable: [function () { return "inherit"; }]
});
function focusableTag(el) { var n = N.name(el); return n === "a" || n === "button" || n === "input" || n === "select" || n === "textarea"; }

/* a click from a script: the same steps as one from the mouse (input.c), check boxes first */
function synthClick(el) {
  if (N.attr(el, "disabled") !== null && focusableTag(el)) return;
  var chk = false, radio = false, before = false;
  if (N.name(el) === "input" && N.ns(el) === 0) {
    var t = str(N.attr(el, "type")).toLowerCase();
    if (t === "checkbox" || t === "radio") { chk = true; radio = t === "radio"; before = N.checked(el); N.setChecked(el, radio ? true : !before); }
  }
  var go = dispatch(el, new MouseEvent("click", { bubbles: true, cancelable: true, view: G, detail: 1 }));
  if (chk) {
    if (!go) N.setChecked(el, before);
    else if (N.checked(el) !== before) { fire(el, "input", true, false); fire(el, "change", true, false); }
    return;
  }
  if (go) N.activate(el);
}
Object.assign(HTMLElement.prototype, {
  click: function () { synthClick(this); },
  focus: function () { N.focus(this); },
  blur: function () { N.blur(this); }
});

/* ---------------------------------------------------------------- form controls */

function formOf(el) {
  var f = N.attr(el, "form");
  if (f !== null) { var e = N.byId(f); return e && N.name(e) === "form" ? e : null; }
  return N.matches(el, "form", true);
}
var INPUT_TYPES = ["hidden", "text", "search", "tel", "url", "email", "password", "date", "month", "week", "time", "datetime-local", "number",
  "range", "color", "checkbox", "radio", "file", "submit", "image", "reset", "button"];
function inputType(el) { var t = str(N.attr(el, "type")).toLowerCase(); return INPUT_TYPES.indexOf(t) >= 0 ? t : "text"; }

/* constraint validation, the part pages use: required, a pattern, lengths, e-mail addresses, numbers in a range */
class ValidityState {
  constructor(el) {
    var v = N.value(el) || "", t = N.name(el) === "input" ? inputType(el) : N.name(el), custom = CUSTOM.get(el) || "";
    var checkable = t === "checkbox" || t === "radio";
    this.valueMissing = N.attr(el, "required") !== null && (checkable ? !N.checked(el) : v === "");
    this.typeMismatch = v !== "" && ((t === "email" && !new RegExp("^[^@ ]+@[^@ ]+$").test(v)) || (t === "url" && !new RegExp("^[a-zA-Z][a-zA-Z0-9+.-]*:").test(v)));
    var pat = N.attr(el, "pattern");
    var re = null;
    if (pat !== null && v !== "") { try { re = new RegExp("^(?:" + pat + ")$", "v"); } catch (e) { re = null; } }
    this.patternMismatch = !!re && !re.test(v);
    var minl = parseInt(N.attr(el, "minlength"), 10), maxl = parseInt(N.attr(el, "maxlength"), 10);
    this.tooShort = v !== "" && minl === minl && v.length < minl;
    this.tooLong = maxl === maxl && v.length > maxl;
    var num = parseFloat(v), lo = parseFloat(N.attr(el, "min")), hi = parseFloat(N.attr(el, "max"));
    this.badInput = (t === "number" || t === "range") && v !== "" && !(num === num);
    this.rangeUnderflow = (t === "number" || t === "range") && num === num && lo === lo && num < lo;
    this.rangeOverflow = (t === "number" || t === "range") && num === num && hi === hi && num > hi;
    this.stepMismatch = false;
    this.customError = custom !== "";
    this.valid = !(this.valueMissing || this.typeMismatch || this.patternMismatch || this.tooShort || this.tooLong || this.badInput ||
                   this.rangeUnderflow || this.rangeOverflow || this.customError);
  }
}
var CUSTOM = new WeakMap();
function validationMessage(el) {
  var s = new ValidityState(el);
  if (s.customError) return CUSTOM.get(el);
  if (s.valueMissing) return "Please fill out this field.";
  if (s.typeMismatch) return "Please enter a valid value.";
  if (s.patternMismatch) return "Please match the requested format.";
  if (s.tooShort || s.tooLong) return "Please use the requested length.";
  if (s.rangeUnderflow || s.rangeOverflow || s.badInput) return "Please enter a number in the allowed range.";
  return "";
}
var validation = {
  validity: [function () { return new ValidityState(this); }],
  validationMessage: [function () { return validationMessage(this); }],
  willValidate: [function () { return N.attr(this, "disabled") === null; }],
  form: [function () { return formOf(this); }],
  labels: [function () { var id = N.attr(this, "id"); var l = id ? N.queryAll(DOCUMENT, "label[for=\"" + cssString(id) + "\"]") : []; var up = N.matches(this, "label", true); if (up && l.indexOf(up) < 0) l.push(up); return toList(l); }]
};
var validationMethods = {
  checkValidity: function () { var ok = new ValidityState(this).valid; if (!ok) fire(this, "invalid", false, true); return ok; },
  reportValidity: function () { return this.checkValidity(); },
  setCustomValidity: function (m) { CUSTOM.set(this, str(m)); }
};

def(HTMLInputElement, Object.assign({
  value: [function () { return str(N.value(this)); }, function (v) { N.setValue(this, str(v)); }],
  defaultValue: [function () { return str(N.attr(this, "value")); }, function (v) { N.setAttr(this, "value", String(v)); }],
  checked: [function () { return N.checked(this); }, function (v) { N.setChecked(this, !!v); }],
  defaultChecked: [function () { return N.attr(this, "checked") !== null; }, function (v) { if (v) N.setAttr(this, "checked", ""); else N.rmAttr(this, "checked"); }],
  type: [function () { return inputType(this); }, function (v) { N.setAttr(this, "type", String(v)); }],
  valueAsNumber: [function () { var n = parseFloat(N.value(this)); return n === n ? n : NaN; }, function (v) { N.setValue(this, String(v)); }],
  maxLength: [function () { var v = parseInt(N.attr(this, "maxlength"), 10); return v === v ? v : -1; }, function (v) { N.setAttr(this, "maxlength", String(v | 0)); }],
  selectionStart: [function () { return str(N.value(this)).length; }],
  selectionEnd: [function () { return str(N.value(this)).length; }]
}, validation));
reflect(HTMLInputElement, ["name", "placeholder", "min", "max", "step", "pattern", "accept", "autocomplete", "alt", ["inputMode", "inputmode"]]);
reflectBool(HTMLInputElement, ["disabled", ["readOnly", "readonly"], "required", "multiple", "autofocus"]);
reflectURL(HTMLInputElement, ["src"]);
Object.assign(HTMLInputElement.prototype, validationMethods, { select: function () {}, setSelectionRange: function () {} });

def(HTMLTextAreaElement, Object.assign({
  value: [function () { return str(N.value(this)); }, function (v) { N.setValue(this, str(v)); }],
  defaultValue: [function () { return N.text(this); }, function (v) { N.setText(this, str(v)); }],
  type: [function () { return "textarea"; }],
  textLength: [function () { return str(N.value(this)).length; }],
  rows: [function () { return parseInt(N.attr(this, "rows"), 10) || 2; }, function (v) { N.setAttr(this, "rows", String(v | 0)); }],
  cols: [function () { return parseInt(N.attr(this, "cols"), 10) || 20; }, function (v) { N.setAttr(this, "cols", String(v | 0)); }]
}, validation));
reflect(HTMLTextAreaElement, ["name", "placeholder"]);
reflectBool(HTMLTextAreaElement, ["disabled", ["readOnly", "readonly"], "required", "autofocus"]);
Object.assign(HTMLTextAreaElement.prototype, validationMethods, { select: function () {}, setSelectionRange: function () {} });

function optionsOf(sel) { return N.queryAll(sel, "option"); }
def(HTMLSelectElement, Object.assign({
  options: [function () { return toColl(optionsOf(this)); }],
  length: [function () { return optionsOf(this).length; }],
  selectedIndex: [function () { return N.selIndex(this); }, function (v) { N.setSelIndex(this, v | 0); }],
  selectedOptions: [function () { var o = optionsOf(this); return toColl(o.filter(function (x) { return N.checked(x); })); }],
  value: [function () { var o = optionsOf(this), i = N.selIndex(this); return i >= 0 && i < o.length ? optionValue(o[i]) : ""; },
          function (v) { v = String(v); var o = optionsOf(this); for (var i = 0; i < o.length; i++) if (optionValue(o[i]) === v) { N.setSelIndex(this, i); return; } N.setSelIndex(this, -1); }],
  type: [function () { return N.attr(this, "multiple") !== null ? "select-multiple" : "select-one"; }]
}, validation));
reflect(HTMLSelectElement, ["name"]);
reflectBool(HTMLSelectElement, ["disabled", "required", "multiple", "autofocus"]);
Object.assign(HTMLSelectElement.prototype, validationMethods, {
  item: function (i) { var o = optionsOf(this); i = i >>> 0; return i < o.length ? o[i] : null; },
  add: function (opt, before) {
    var ref = typeof before === "number" ? optionsOf(this)[before] : before;
    if (ref && N.parent(ref)) N.insert(N.parent(ref), opt, ref); else N.insert(this, opt, null);
  },
  remove: function (i) {
    if (arguments.length === 0) { Node.prototype.remove.call(this); return; }
    var o = optionsOf(this)[i | 0];
    if (o) Node.prototype.remove.call(o);
  }
});

function collapse(s) { return s.split(WS).filter(function (x) { return x !== ""; }).join(" "); }
function optionValue(o) { var v = N.attr(o, "value"); return v === null ? collapse(N.text(o)) : v; }
def(HTMLOptionElement, {
  value: [function () { return optionValue(this); }, function (v) { N.setAttr(this, "value", String(v)); }],
  text: [function () { return collapse(N.text(this)); }, function (v) { N.setText(this, str(v)); }],
  label: [function () { var l = N.attr(this, "label"); return l === null ? collapse(N.text(this)) : l; }, function (v) { N.setAttr(this, "label", String(v)); }],
  selected: [function () { return N.checked(this); }, function (v) { N.setChecked(this, !!v); }],
  defaultSelected: [function () { return N.attr(this, "selected") !== null; }, function (v) { if (v) N.setAttr(this, "selected", ""); else N.rmAttr(this, "selected"); }],
  index: [function () { var s = N.matches(this, "select", true); return s ? optionsOf(s).indexOf(this) : 0; }],
  form: [function () { var s = N.matches(this, "select", true); return s ? formOf(s) : null; }]
});
reflectBool(HTMLOptionElement, ["disabled"]);

function controlsOf(form) {
  var all = N.queryAll(DOCUMENT, "input, select, textarea, button, fieldset, output");
  return all.filter(function (el) { return formOf(el) === form && !(N.name(el) === "input" && inputType(el) === "image"); });
}
def(HTMLFormElement, {
  elements: [function () { return toColl(controlsOf(this)); }],
  length: [function () { return controlsOf(this).length; }],
  action: [function () { var a = N.attr(this, "action"); var r = a ? N.resolve(a) : null; return r === null ? N.info()[0] : r; }, function (v) { N.setAttr(this, "action", String(v)); }],
  method: [function () { var m = str(N.attr(this, "method")).toLowerCase(); return m === "post" || m === "dialog" ? m : "get"; }, function (v) { N.setAttr(this, "method", String(v)); }],
  enctype: [function () { return str(N.attr(this, "enctype")) || "application/x-www-form-urlencoded"; }]
});
reflect(HTMLFormElement, ["name", "target", ["acceptCharset", "accept-charset"], "autocomplete"]);
reflectBool(HTMLFormElement, [["noValidate", "novalidate"]]);
Object.assign(HTMLFormElement.prototype, {
  submit: function () { N.submit(this); },
  requestSubmit: function (submitter) {
    if (!this.checkValidity()) return;
    var ev = new SubmitEvent("submit", { bubbles: true, cancelable: true, submitter: submitter || null });
    if (dispatch(this, ev)) N.submit(this);
  },
  reset: function () {
    if (!fire(this, "reset", true, true)) return;
    controlsOf(this).forEach(function (el) {
      var n = N.name(el);
      if (n === "input") { var t = inputType(el); if (t === "checkbox" || t === "radio") N.setChecked(el, N.attr(el, "checked") !== null); else N.setValue(el, str(N.attr(el, "value"))); }
      else if (n === "textarea") N.setValue(el, N.text(el));
      else if (n === "select") { var o = optionsOf(el), k = -1; for (var i = 0; i < o.length; i++) if (N.attr(o[i], "selected") !== null) k = i; N.setSelIndex(el, k < 0 && o.length && N.attr(el, "multiple") === null ? 0 : k); }
    });
  },
  checkValidity: function () {
    var ok = true;
    controlsOf(this).forEach(function (el) { if (typeof el.checkValidity === "function" && !el.checkValidity()) ok = false; });
    return ok;
  },
  reportValidity: function () { return this.checkValidity(); }
});

def(HTMLButtonElement, Object.assign({
  type: [function () { var t = str(N.attr(this, "type")).toLowerCase(); return t === "reset" || t === "button" ? t : "submit"; }, function (v) { N.setAttr(this, "type", String(v)); }]
}, validation));
reflect(HTMLButtonElement, ["name", "value"]);
reflectBool(HTMLButtonElement, ["disabled", "autofocus"]);
Object.assign(HTMLButtonElement.prototype, validationMethods);

def(HTMLLabelElement, {
  htmlFor: [function () { return str(N.attr(this, "for")); }, function (v) { N.setAttr(this, "for", String(v)); }],
  control: [function () { var f = N.attr(this, "for"); if (f !== null) return N.byId(f); return N.query(this, "input, select, textarea, button"); }],
  form: [function () { var c = this.control; return c ? formOf(c) : null; }]
});

/* ---------------------------------------------------------------- links, pictures, scripts */

var URL_RE = new RegExp("^([a-zA-Z][a-zA-Z0-9+.-]*:)(?://(?:[^/?#@]*@)?(\\[[^\\]]*\\]|[^/?#:]*)(?::([0-9]*))?)?([^?#]*)(\\?[^#]*)?(#.*)?$");
function parseURL(href) {
  var m = URL_RE.exec(href);
  if (!m) return { href: href, protocol: "", host: "", hostname: "", port: "", pathname: "", search: "", hash: "", origin: "null" };
  var protocol = m[1].toLowerCase(), hostname = (m[2] || "").toLowerCase(), port = m[3] || "";
  var host = hostname + (port ? ":" + port : "");
  var special = protocol === "http:" || protocol === "https:", ws = protocol === "ws:" || protocol === "wss:";
  return { href: href, protocol: protocol, host: host, hostname: hostname, port: port, pathname: m[4] || (special || ws ? "/" : ""),
           search: m[5] && m[5] !== "?" ? m[5] : "", hash: m[6] && m[6] !== "#" ? m[6] : "",
           origin: special ? protocol + "//" + host : ws ? protocol + "//" + hostname + (port && port !== (protocol === "ws:" ? "80" : "443") ? ":" + port : "") : "null" };
}
var URL_PARTS = ["protocol", "host", "hostname", "port", "pathname", "search", "hash", "origin"];

/* URL and URLSearchParams (the WHATWG URL standard: parsing and resolving are Hatate's, web_url_resolve; the parts are cut out
 * of the result; application/x-www-form-urlencoded as in its section 5) */
var FORM_ESCAPES = new RegExp("[!'()~]", "g"), PERCENT_RUNS = new RegExp("(%[0-9A-Fa-f]{2})+", "g");
function formEncode(s) {
  return encodeURIComponent(String(s)).replace(FORM_ESCAPES, function (c) { return "%" + c.charCodeAt(0).toString(16).toUpperCase(); }).split("%20").join("+");
}
function formDecode(s) {
  s = s.split("+").join(" ");
  try { return decodeURIComponent(s); }
  catch (e) { return s.replace(PERCENT_RUNS, function (run) { try { return decodeURIComponent(run); } catch (e2) { return run; } }); }
}
class URLSearchParams {
  constructor(init) {
    this._list = [];
    this._url = null;
    if (init === undefined || init === null) return;
    if (typeof init === "object" && typeof init[Symbol.iterator] === "function") {
      for (var pair of init) {
        var a = Array.from(pair);
        if (a.length !== 2) throw new TypeError("URLSearchParams: each pair needs a name and a value");
        this._list.push([String(a[0]), String(a[1])]);
      }
    } else if (typeof init === "object") {
      var self = this;
      Object.keys(init).forEach(function (k) { self._list.push([k, String(init[k])]); });
    } else {
      var s = String(init);
      this._parse(s.charAt(0) === "?" ? s.slice(1) : s);
    }
  }
  _parse(s) {
    var list = [];
    s.split("&").forEach(function (part) {
      if (part === "") return;
      var i = part.indexOf("=");
      list.push([formDecode(i < 0 ? part : part.slice(0, i)), formDecode(i < 0 ? "" : part.slice(i + 1))]);
    });
    this._list = list;
  }
  _update() { if (this._url) { var q = this.toString(); this._url._set("search", q ? "?" + q : ""); } }
  get size() { return this._list.length; }
  append(k, v) { this._list.push([String(k), String(v)]); this._update(); }
  delete(k, v) { k = String(k); this._list = this._list.filter(function (p) { return p[0] !== k || (v !== undefined && p[1] !== String(v)); }); this._update(); }
  get(k) { k = String(k); for (var i = 0; i < this._list.length; i++) if (this._list[i][0] === k) return this._list[i][1]; return null; }
  getAll(k) { k = String(k); return this._list.filter(function (p) { return p[0] === k; }).map(function (p) { return p[1]; }); }
  has(k, v) { k = String(k); return this._list.some(function (p) { return p[0] === k && (v === undefined || p[1] === String(v)); }); }
  set(k, v) {
    k = String(k); v = String(v);
    var found = false;
    this._list = this._list.filter(function (p) { if (p[0] !== k) return true; if (found) return false; found = true; p[1] = v; return true; });
    if (!found) this._list.push([k, v]);
    this._update();
  }
  sort() {
    this._list = this._list.map(function (p, i) { return [p, i]; })
      .sort(function (a, b) { return a[0][0] < b[0][0] ? -1 : a[0][0] > b[0][0] ? 1 : a[1] - b[1]; }).map(function (x) { return x[0]; });
    this._update();
  }
  forEach(cb, thisArg) { var self = this; this._list.slice().forEach(function (p) { cb.call(thisArg, p[1], p[0], self); }); }
  keys() { return this._list.map(function (p) { return p[0]; })[Symbol.iterator](); }
  values() { return this._list.map(function (p) { return p[1]; })[Symbol.iterator](); }
  entries() { return this._list.map(function (p) { return [p[0], p[1]]; })[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
  toString() { return this._list.map(function (p) { return formEncode(p[0]) + "=" + formEncode(p[1]); }).join("&"); }
}
function buildURL(u) { return u.protocol + (u.host !== "" || u.protocol === "file:" ? "//" + u.host : "") + u.pathname + u.search + u.hash; }
class URL {
  constructor(url, base) {
    var abs = N.resolveWith(String(url), base === undefined ? undefined : String(base));
    if (abs === null) throw new TypeError("Invalid URL: " + String(url));
    this._href = abs;
    this._params = null;
  }
  static canParse(url, base) { return N.resolveWith(String(url), base === undefined ? undefined : String(base)) !== null; }
  _set(part, v) {
    var u = parseURL(this._href);
    u[part] = v;
    if (part === "hostname" || part === "port") u.host = u.hostname + (u.port ? ":" + u.port : "");
    var href = buildURL(u), abs = N.resolveWith(href);
    this._href = abs === null ? href : abs;
  }
  get href() { return this._href; }
  set href(v) {
    var abs = N.resolveWith(String(v));
    if (abs === null) throw new TypeError("Invalid URL: " + String(v));
    this._href = abs;
    if (this._params) this._params._parse(this.search.slice(1));
  }
  get username() { return ""; }
  get password() { return ""; }
  get origin() { return parseURL(this._href).origin; }
  get protocol() { return parseURL(this._href).protocol; }
  get host() { return parseURL(this._href).host; }
  get hostname() { return parseURL(this._href).hostname; }
  get port() { return parseURL(this._href).port; }
  get pathname() { return parseURL(this._href).pathname; }
  get search() { return parseURL(this._href).search; }
  get hash() { return parseURL(this._href).hash; }
  get searchParams() { if (!this._params) { this._params = new URLSearchParams(this.search); this._params._url = this; } return this._params; }
  set protocol(v) { v = String(v); this._set("protocol", (v.charAt(v.length - 1) === ":" ? v : v + ":").toLowerCase()); }
  set hostname(v) { this._set("hostname", String(v)); }
  set port(v) { this._set("port", String(v)); }
  set pathname(v) { v = String(v); this._set("pathname", v.charAt(0) === "/" ? v : "/" + v); }
  set search(v) {
    v = String(v);
    if (v !== "" && v.charAt(0) !== "?") v = "?" + v;
    this._set("search", v === "?" ? "" : v);
    if (this._params) this._params._parse(this.search.slice(1));
  }
  set hash(v) { v = String(v); if (v !== "" && v.charAt(0) !== "#") v = "#" + v; this._set("hash", v === "#" ? "" : v); }
  toString() { return this._href; }
  toJSON() { return this._href; }
}
function urlParts(C, getHref) {
  var props = {};
  URL_PARTS.forEach(function (k) { props[k] = [function () { return parseURL(getHref(this))[k]; }]; });
  def(C, props);
}

reflectURL(HTMLAnchorElement, ["href"]);
reflect(HTMLAnchorElement, ["target", "rel", "download", "hreflang", "type"]);
def(HTMLAnchorElement, { text: [function () { return N.text(this); }, function (v) { N.setText(this, str(v)); }] });
urlParts(HTMLAnchorElement, function (a) { return a.href; });
HTMLAnchorElement.prototype.toString = function () { return this.href; };

reflectURL(HTMLImageElement, ["src"]);
reflect(HTMLImageElement, ["alt", "srcset", "sizes", ["crossOrigin", "crossorigin"], "loading", "decoding"]);
def(HTMLImageElement, {
  width: [function () { var r = N.rect(this); return r ? Math.round(r[2]) : parseInt(N.attr(this, "width"), 10) || 0; }, function (v) { N.setAttr(this, "width", String(v | 0)); }],
  height: [function () { var r = N.rect(this); return r ? Math.round(r[3]) : parseInt(N.attr(this, "height"), 10) || 0; }, function (v) { N.setAttr(this, "height", String(v | 0)); }],
  naturalWidth: [function () { return 0; }],
  naturalHeight: [function () { return 0; }],
  complete: [function () { return true; }],
  currentSrc: [function () { return this.src; }]
});

reflectURL(HTMLScriptElement, ["src"]);
reflect(HTMLScriptElement, ["type", "charset", ["crossOrigin", "crossorigin"], "integrity"]);
reflectBool(HTMLScriptElement, ["async", "defer", ["noModule", "nomodule"]]);
def(HTMLScriptElement, { text: [function () { return N.text(this); }, function (v) { N.setText(this, str(v)); }] });

/* ---------------------------------------------------------------- the document */

def(Document, {
  documentElement: [function () { var k = N.ekids(this); return k.length ? k[0] : null; }],
  head: [function () { return N.head(); }],
  body: [function () { return N.body(); }],
  title: [function () { return N.title(); },
          function (v) {
            var t = N.query(this, "title");
            if (!t) { var h = N.head(); if (!h) return; t = N.create("title"); N.insert(h, t, null); }
            N.setText(t, str(v));
          }],
  URL: [function () { return N.info()[0]; }],
  documentURI: [function () { return N.info()[0]; }],
  location: [function () { return LOCATION; }, function (v) { LOCATION.href = v; }],
  domain: [function () { return parseURL(N.info()[0]).hostname; }],
  referrer: [function () { return ""; }],
  cookie: [function () { return N.cookieGet(); }, function (v) { N.cookieSet(String(v)); }],
  readyState: [function () { return READY; }],
  compatMode: [function () { return N.info()[2] === 2 ? "BackCompat" : "CSS1Compat"; }],
  characterSet: [function () { return N.info()[1]; }],
  charset: [function () { return N.info()[1]; }],
  inputEncoding: [function () { return N.info()[1]; }],
  contentType: [function () { return "text/html"; }],
  defaultView: [function () { return G; }],
  activeElement: [function () { return N.active(); }],
  currentScript: [function () { return N.currentScript(); }],
  forms: [function () { return toColl(N.byTag(this, "form")); }],
  images: [function () { return toColl(N.byTag(this, "img")); }],
  links: [function () { return toColl(N.queryAll(this, "a[href], area[href]")); }],
  scripts: [function () { return toColl(N.byTag(this, "script")); }],
  doctype: [function () { var k = N.kids(this); for (var i = 0; i < k.length; i++) if (N.type(k[i]) === 10) return k[i]; return null; }],
  children: [function () { return toColl(N.ekids(this)); }],
  childElementCount: [function () { return N.ekids(this).length; }],
  firstElementChild: [function () { var k = N.ekids(this); return k.length ? k[0] : null; }],
  scrollingElement: [function () { return N.ekids(this)[0] || null; }],
  visibilityState: [function () { return "visible"; }],
  hidden: [function () { return false; }]
});
function made(el) { if (N.ns(el) === 0 && N.name(el) === "script") { DYN.add(el); DYN_COUNT++; } return el; }
var NS_NUMBERS = { "http://www.w3.org/1999/xhtml": 0, "http://www.w3.org/2000/svg": 1, "http://www.w3.org/1998/Math/MathML": 2 };
Object.assign(Document.prototype, {
  getElementById: function (id) { return N.byId(String(id)); },
  getElementsByName: function (n) { return toList(N.queryAll(this, "[name=\"" + cssString(n) + "\"]")); },
  createElement: function (t) { return made(N.create(String(t))); },
  createElementNS: function (ns, q) {
    var n = NS_NUMBERS[ns], local = String(q), i = local.indexOf(":");
    if (i >= 0) local = local.slice(i + 1);
    return made(N.createNS(n === undefined ? 3 : n, local));
  },
  createTextNode: function (s) { return N.createText(String(s)); },
  createComment: function (s) { return N.createComment(String(s)); },
  createDocumentFragment: function () { return N.createFragment(); },
  createEvent: function (kind) {
    kind = String(kind).toLowerCase();
    var C = kind.indexOf("mouse") >= 0 ? MouseEvent : kind.indexOf("key") >= 0 ? KeyboardEvent : kind.indexOf("custom") >= 0 ? CustomEvent : Event;
    return new C("");
  },
  write: function () { N.write(Array.prototype.join.call(arguments, "")); },
  writeln: function () { N.write(Array.prototype.join.call(arguments, "") + "\n"); },
  open: function () { return this; },
  close: function () {},
  hasFocus: function () { return true; },
  elementFromPoint: function (x, y) { return N.hit(+x, +y); },
  getSelection: function () { return G.getSelection(); },
  importNode: function (n, deep) { return N.clone(n, !!deep); },
  adoptNode: function (n) { var p = N.parent(n); if (p) N.remove(p, n); return n; }
});

/* ================================================================ mutation observers (DOM 4.3) */

var MO_REGS = [], MO_PENDING = false;
class MutationRecord {
  constructor(type, target, added, removed, prev, next, attr, old) {
    this.type = type; this.target = target; this.addedNodes = toList(added); this.removedNodes = toList(removed);
    this.previousSibling = prev; this.nextSibling = next; this.attributeName = attr; this.attributeNamespace = null; this.oldValue = old;
  }
}
class MutationObserver {
  constructor(callback) {
    if (typeof callback !== "function") throw new TypeError("MutationObserver: the callback is not a function");
    this._cb = callback;
    this._records = [];
  }
  observe(target, options) {
    if (!(target instanceof Node)) throw new TypeError("MutationObserver.observe: the target is not a node");
    options = options || {};
    var o = {
      childList: !!options.childList, subtree: !!options.subtree,
      attributes: options.attributes !== undefined ? !!options.attributes : options.attributeOldValue !== undefined || options.attributeFilter !== undefined,
      characterData: options.characterData !== undefined ? !!options.characterData : options.characterDataOldValue !== undefined,
      attributeOldValue: !!options.attributeOldValue, characterDataOldValue: !!options.characterDataOldValue,
      attributeFilter: options.attributeFilter !== undefined ? Array.from(options.attributeFilter, String) : null
    };
    if (!o.childList && !o.attributes && !o.characterData) throw new TypeError("MutationObserver.observe: one of childList, attributes and characterData must be true");
    if ((o.attributeOldValue || o.attributeFilter) && !o.attributes) throw new TypeError("MutationObserver.observe: attribute options without attributes");
    if (o.characterDataOldValue && !o.characterData) throw new TypeError("MutationObserver.observe: characterDataOldValue without characterData");
    for (var i = 0; i < MO_REGS.length; i++) if (MO_REGS[i].obs === this && MO_REGS[i].target === target) { MO_REGS[i].options = o; return; }
    MO_REGS.push({ obs: this, target: target, options: o });
    N.observing(MO_REGS.length);
  }
  disconnect() {
    var self = this;
    MO_REGS = MO_REGS.filter(function (r) { return r.obs !== self; });
    this._records = [];
    N.observing(MO_REGS.length);
  }
  takeRecords() { var r = this._records; this._records = []; return r; }
}
/* a mutation the engine reported: a record for every observer whose registration covers the target (each observer once) */
function moQueue(kind, target, added, removed, prev, next, attr, old) {
  var type = kind === 1 ? "childList" : kind === 2 ? "attributes" : "characterData", hits = [];
  if (attr !== null && N.type(target) === 1 && N.ns(target) === 0) attr = attr.toLowerCase();
  for (var i = 0; i < MO_REGS.length; i++) {
    var r = MO_REGS[i], o = r.options;
    if (r.target !== target && !(o.subtree && N.contains(r.target, target))) continue;
    if ((kind === 1 && !o.childList) || (kind === 3 && !o.characterData)) continue;
    if (kind === 2 && (!o.attributes || (o.attributeFilter && o.attributeFilter.indexOf(attr) < 0))) continue;
    var wants = kind === 2 ? o.attributeOldValue : kind === 3 ? o.characterDataOldValue : false, found = false;
    for (var j = 0; j < hits.length; j++) if (hits[j].obs === r.obs) { found = true; if (wants) hits[j].old = true; }
    if (!found) hits.push({ obs: r.obs, old: wants });
  }
  hits.forEach(function (h) {
    h.obs._records.push(new MutationRecord(type, target, added ? [added] : [], removed ? [removed] : [], prev, next, kind === 2 ? attr : null, h.old ? old : null));
  });
  if (hits.length && !MO_PENDING) { MO_PENDING = true; Promise.resolve().then(moDeliver); }
}
function moDeliver() {
  MO_PENDING = false;
  var observers = [];
  MO_REGS.forEach(function (r) { if (observers.indexOf(r.obs) < 0) observers.push(r.obs); });
  observers.forEach(function (obs) {
    var recs = obs.takeRecords();
    if (recs.length) { try { obs._cb.call(obs, recs, obs); } catch (e) { N.reportError(e); } }
  });
}

/* ================================================================ text, forms and requests (Encoding, XHR, Fetch) */

function bytesOf(x) {
  if (x instanceof ArrayBuffer) return x;
  if (ArrayBuffer.isView(x)) return x.buffer.slice(x.byteOffset, x.byteOffset + x.byteLength);
  return null;
}
class TextEncoder {
  get encoding() { return "utf-8"; }
  encode(s) { return new Uint8Array(N.utf8Encode(s === undefined ? "" : String(s))); }
}
class TextDecoder {
  constructor(label, options) {
    label = label === undefined ? "utf-8" : String(label).trim().toLowerCase();
    if (["utf-8", "utf8", "unicode-1-1-utf-8"].indexOf(label) < 0) throw new RangeError("TextDecoder: only utf-8 is supported here, not " + label);
    this.fatal = !!(options && options.fatal);
    this.ignoreBOM = !!(options && options.ignoreBOM);
  }
  get encoding() { return "utf-8"; }
  decode(input) {
    if (input === undefined || input === null) return "";
    var b = bytesOf(input);
    if (!b) throw new TypeError("TextDecoder.decode: the argument is not a buffer");
    return N.utf8Decode(b);
  }
}

/* the File API (W3C): a Blob is bytes and a type, kept where the page cannot change them; a File adds a name and a date */
var BLOBS = new WeakMap();
function blobBytes(parts) {
  var chunks = [], total = 0;
  if (parts !== undefined && parts !== null) {
    if (typeof parts !== "object" || typeof parts[Symbol.iterator] !== "function") throw new TypeError("Blob: the parts are not a sequence");
    for (var p of parts) {
      var u;
      if (p instanceof Blob) u = BLOBS.get(p).bytes;
      else if (p instanceof ArrayBuffer) u = new Uint8Array(p.slice(0));
      else if (ArrayBuffer.isView(p)) u = new Uint8Array(p.buffer.slice(p.byteOffset, p.byteOffset + p.byteLength));
      else u = new Uint8Array(N.utf8Encode(String(p)));
      chunks.push(u);
      total += u.length;
    }
  }
  var all = new Uint8Array(total), o = 0;
  chunks.forEach(function (u) { all.set(u, o); o += u.length; });
  return all;
}
function blobType(t) {
  t = t === undefined || t === null ? "" : String(t);
  for (var i = 0; i < t.length; i++) { var c = t.charCodeAt(i); if (c < 32 || c > 126) return ""; }
  return t.toLowerCase();
}
class Blob {
  constructor(parts, options) { BLOBS.set(this, { bytes: blobBytes(parts), type: blobType(options && options.type) }); }
  get size() { return BLOBS.get(this).bytes.length; }
  get type() { return BLOBS.get(this).type; }
  slice(start, end, type) {
    var u = BLOBS.get(this).bytes, n = u.length;
    function at(v, d) { if (v === undefined) return d; v = Math.trunc(+v) || 0; return v < 0 ? Math.max(n + v, 0) : Math.min(v, n); }
    var a = at(start, 0), b = Math.max(at(end, n), a), r = Object.create(Blob.prototype);
    BLOBS.set(r, { bytes: u.slice(a, b), type: blobType(type) });
    return r;
  }
  arrayBuffer() { return Promise.resolve(BLOBS.get(this).bytes.slice().buffer); }
  bytes() { return Promise.resolve(BLOBS.get(this).bytes.slice()); }
  text() { return Promise.resolve(N.utf8Decode(BLOBS.get(this).bytes.slice().buffer)); }
  stream() { throw new TypeError("Blob.stream: streams are not supported here"); }
  get [Symbol.toStringTag]() { return "Blob"; }
}
class File extends Blob {
  constructor(bits, name, options) {
    if (arguments.length < 2) throw new TypeError("File: a name is needed");
    super(bits, options);
    var b = BLOBS.get(this);
    b.name = String(name);
    b.modified = options && options.lastModified !== undefined ? Number(options.lastModified) : Date.now();
  }
  get name() { return BLOBS.get(this).name; }
  get lastModified() { return BLOBS.get(this).modified; }
  get webkitRelativePath() { return ""; }
  get [Symbol.toStringTag]() { return "File"; }
}
class FileList {
  constructor(files) { BLOBS.set(this, files); for (var i = 0; i < files.length; i++) this[i] = files[i]; }
  get length() { return BLOBS.get(this).length; }
  item(i) { return BLOBS.get(this)[i >>> 0] || null; }
  [Symbol.iterator]() { return BLOBS.get(this).slice()[Symbol.iterator](); }
}
/* input.files: the file the person chose for the input (the browser reads it again when another one is chosen) */
var CHOSEN = new WeakMap();
function filesOf(el) {
  var v = N.chosenVersion(el), c = CHOSEN.get(el);
  if (!v) return new FileList([]);
  if (!c || c.v !== v) {
    var f = N.chosenFile(el);
    c = { v: v, list: new FileList(f ? [new File([f[1]], f[0], { type: f[2], lastModified: f[3] })] : []) };
    CHOSEN.set(el, c);
  }
  return c.list;
}
function asEntryValue(v, filename) {
  if (!(v instanceof Blob)) return String(v);
  if (v instanceof File && filename === undefined) return v;
  var b = BLOBS.get(v);
  return new File([v], filename !== undefined ? String(filename) : v instanceof File ? b.name : "blob", { type: b.type, lastModified: b.modified });
}

/* FormData: the entry list of a form (HTML 4.10.21.4), its values strings or Files */
class FormData {
  constructor(form) {
    this._list = [];
    if (form === undefined) return;
    if (!(form instanceof HTMLFormElement)) throw new TypeError("FormData: the argument is not a form");
    var list = this._list;
    controlsOf(form).forEach(function (el) {
      var n = N.name(el), name = N.attr(el, "name");
      if (!name || N.attr(el, "disabled") !== null || N.matches(el, "fieldset[disabled] *", false)) return;
      if (n === "input") {
        var t = inputType(el);
        if (t === "submit" || t === "reset" || t === "button" || t === "image") return;
        if (t === "file") {                                                    /* no file chosen: an empty one without a name */
          var fl = filesOf(el);
          if (fl.length) for (var i = 0; i < fl.length; i++) list.push([name, fl[i]]);
          else list.push([name, new File([], "", { type: "application/octet-stream" })]);
          return;
        }
        if ((t === "checkbox" || t === "radio") && !N.checked(el)) return;
        list.push([name, str(N.value(el))]);
      } else if (n === "select") {
        optionsOf(el).forEach(function (o) { if (N.checked(o) && N.attr(o, "disabled") === null) list.push([name, optionValue(o)]); });
      } else if (n === "textarea") list.push([name, str(N.value(el))]);
    });
  }
  append(n, v, filename) { this._list.push([String(n), asEntryValue(v, filename)]); }
  delete(n) { n = String(n); this._list = this._list.filter(function (p) { return p[0] !== n; }); }
  get(n) { n = String(n); for (var i = 0; i < this._list.length; i++) if (this._list[i][0] === n) return this._list[i][1]; return null; }
  getAll(n) { n = String(n); return this._list.filter(function (p) { return p[0] === n; }).map(function (p) { return p[1]; }); }
  has(n) { n = String(n); return this._list.some(function (p) { return p[0] === n; }); }
  set(n, v, filename) {
    n = String(n); v = asEntryValue(v, filename);
    var found = false;
    this._list = this._list.filter(function (p) { if (p[0] !== n) return true; if (found) return false; found = true; p[1] = v; return true; });
    if (!found) this._list.push([n, v]);
  }
  forEach(cb, thisArg) { var self = this; this._list.slice().forEach(function (p) { cb.call(thisArg, p[1], p[0], self); }); }
  keys() { return this._list.map(function (p) { return p[0]; })[Symbol.iterator](); }
  values() { return this._list.map(function (p) { return p[1]; })[Symbol.iterator](); }
  entries() { return this._list.map(function (p) { return [p[0], p[1]]; })[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
}
/* multipart/form-data (HTML 4.10.21.8, RFC 7578): bytes, since files are */
function crlf(s) { return s.split("\r\n").join("\n").split("\r").join("\n").split("\n").join("\r\n"); }
function mpEscape(s) { return s.split("\r").join("%0D").split("\n").join("%0A").split("\"").join("%22"); }
function multipart(fd, boundary) {
  var parts = [];
  fd._list.forEach(function (p) {
    var head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + mpEscape(crlf(p[0])) + "\"";
    if (p[1] instanceof Blob) {
      parts.push(head + "; filename=\"" + mpEscape(p[1].name) + "\"\r\nContent-Type: " + (p[1].type || "application/octet-stream") + "\r\n\r\n");
      parts.push(p[1]);
      parts.push("\r\n");
    } else parts.push(head + "\r\n\r\n" + crlf(p[1]) + "\r\n");
  });
  parts.push("--" + boundary + "--\r\n");
  return blobBytes(parts).buffer;
}

/* Fetch 5.2 "extract a body": [a string or an ArrayBuffer, the Content-Type it brings] */
function extractBody(body) {
  if (body === null || body === undefined) return [null, null];
  if (typeof body === "string") return [body, "text/plain;charset=UTF-8"];
  if (body instanceof URLSearchParams) return [body.toString(), "application/x-www-form-urlencoded;charset=UTF-8"];
  if (body instanceof FormData) {
    var b = "----KyoukoFormBoundary" + Math.floor(Math.random() * 1e16).toString(36) + Date.now().toString(36);
    return [multipart(body, b), "multipart/form-data; boundary=" + b];
  }
  if (body instanceof Blob) { var bt = BLOBS.get(body); return [bt.bytes.slice().buffer, bt.type || null]; }
  var bytes = bytesOf(body);
  if (bytes) return [bytes.slice(0), null];
  return [String(body), "text/plain;charset=UTF-8"];
}

var HEADER_NAME = new RegExp("^[!#$%&'*+.^_`|~0-9A-Za-z-]+$"), HEADER_BAD = new RegExp("[\\0\\r\\n]");
var HEADER_TRIM = new RegExp("^[ \\t\\r\\n]+|[ \\t\\r\\n]+$", "g");
var FORBIDDEN_HEADERS = ["accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method", "connection",
  "content-length", "cookie", "cookie2", "date", "dnt", "expect", "host", "keep-alive", "origin", "referer", "set-cookie", "te", "trailer",
  "transfer-encoding", "upgrade", "via"];
function forbiddenHeader(n) { n = n.toLowerCase(); return FORBIDDEN_HEADERS.indexOf(n) >= 0 || n.slice(0, 6) === "proxy-" || n.slice(0, 4) === "sec-"; }
function headerValue(v) { return String(v).replace(HEADER_TRIM, ""); }

/* Headers (Fetch 5.1): a guarded list; "request" drops the forbidden request headers, "immutable" refuses every change */
class Headers {
  constructor(init) {
    this._list = [];
    this._guard = "none";
    this._fill(init);
  }
  _fill(init) {
    if (init === undefined || init === null) return;
    var self = this;
    if (init instanceof Headers) init._list.forEach(function (p) { self.append(p[0], p[1]); });
    else if (typeof init === "object" && typeof init[Symbol.iterator] === "function") {
      for (var pair of init) {
        var a = Array.from(pair);
        if (a.length !== 2) throw new TypeError("Headers: each header is a name and a value");
        this.append(a[0], a[1]);
      }
    } else if (typeof init === "object") Object.keys(init).forEach(function (k) { self.append(k, init[k]); });
    else throw new TypeError("Headers: not a record or a sequence of pairs");
  }
  _name(n) {
    n = String(n);
    if (!HEADER_NAME.test(n)) throw new TypeError("Headers: \"" + n + "\" is not a valid header name");
    return n.toLowerCase();
  }
  _may(k) {
    if (this._guard === "immutable") throw new TypeError("Headers: these headers cannot be changed");
    return !(this._guard === "request" && forbiddenHeader(k));
  }
  append(n, v) {
    var k = this._name(n);
    v = headerValue(v);
    if (HEADER_BAD.test(v)) throw new TypeError("Headers: the value of " + k + " is not valid");
    if (this._may(k)) this._list.push([k, v]);
  }
  delete(n) { var k = this._name(n); if (this._may(k)) this._list = this._list.filter(function (p) { return p[0] !== k; }); }
  get(n) {
    var k = this._name(n), v = this._list.filter(function (p) { return p[0] === k; }).map(function (p) { return p[1]; });
    return v.length ? v.join(", ") : null;
  }
  getSetCookie() { return this._list.filter(function (p) { return p[0] === "set-cookie"; }).map(function (p) { return p[1]; }); }
  has(n) { var k = this._name(n); return this._list.some(function (p) { return p[0] === k; }); }
  set(n, v) {
    var k = this._name(n);
    v = headerValue(v);
    if (HEADER_BAD.test(v)) throw new TypeError("Headers: the value of " + k + " is not valid");
    if (!this._may(k)) return;
    var found = false;
    this._list = this._list.filter(function (p) { if (p[0] !== k) return true; if (found) return false; found = true; p[1] = v; return true; });
    if (!found) this._list.push([k, v]);
  }
  _sorted() {
    var names = [], self = this, out = [];
    this._list.forEach(function (p) { if (names.indexOf(p[0]) < 0) names.push(p[0]); });
    names.sort().forEach(function (k) {
      if (k === "set-cookie") self.getSetCookie().forEach(function (v) { out.push([k, v]); });
      else out.push([k, self.get(k)]);
    });
    return out;
  }
  forEach(cb, thisArg) { var self = this; this._sorted().forEach(function (p) { cb.call(thisArg, p[1], p[0], self); }); }
  keys() { return this._sorted().map(function (p) { return p[0]; })[Symbol.iterator](); }
  values() { return this._sorted().map(function (p) { return p[1]; })[Symbol.iterator](); }
  entries() { return this._sorted()[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
  _lines() { return this._list.map(function (p) { return p[0] + ": " + p[1] + "\r\n"; }).join(""); }
}
function headersFrom(text) {
  var h = new Headers();
  text.split("\n").forEach(function (line) {
    var i = line.indexOf(":");
    if (i > 0) h._list.push([line.slice(0, i).trim().toLowerCase(), line.slice(i + 1).trim()]);
  });
  h._guard = "immutable";
  return h;
}

/* the body of a Request or a Response: read once, as text, JSON, bytes */
function takeBody(r) {
  if (r.bodyUsed) return Promise.reject(new TypeError("the body has been read already"));
  r.bodyUsed = true;
  return Promise.resolve(r._body);
}
var BODY = {
  text: function () { return takeBody(this).then(function (b) { return b === null ? "" : typeof b === "string" ? b : N.utf8Decode(b); }); },
  json: function () { return this.text().then(function (t) { return JSON.parse(t); }); },
  arrayBuffer: function () { return takeBody(this).then(function (b) { return b === null ? new ArrayBuffer(0) : typeof b === "string" ? N.utf8Encode(b) : b.slice(0); }); },
  bytes: function () { return this.arrayBuffer().then(function (b) { return new Uint8Array(b); }); },
  formData: function () {
    return this.text().then(function (t) { var fd = new FormData(); new URLSearchParams(t).forEach(function (v, k) { fd.append(k, v); }); return fd; });
  },
  blob: function () {
    var type = this.headers ? this.headers.get("content-type") : null;
    return this.arrayBuffer().then(function (b) { return new Blob([b], { type: type || "" }); });
  }
};

/* (objects without a prototype: "constructor" or what a page puts on Object.prototype is no mode; review F6) */
var METHODS = ["DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT"], MODES = Object.assign(Object.create(null), { "cors": 0, "same-origin": 1, "no-cors": 2 }),
    CREDS = Object.assign(Object.create(null), { "omit": 0, "same-origin": 1, "include": 2 });
function normMethod(m) {
  m = String(m);
  if (!HEADER_NAME.test(m)) throw new TypeError("\"" + m + "\" is not a valid method");
  var u = m.toUpperCase();
  if (u === "CONNECT" || u === "TRACE" || u === "TRACK") throw new TypeError("the method " + u + " is forbidden");
  return METHODS.indexOf(u) >= 0 ? u : m;
}

class Request {
  constructor(input, init) {
    init = init || {};
    var src = input instanceof Request ? input : null;
    var url = src ? src.url : N.resolve(String(input));
    if (url === null) throw new TypeError("Request: \"" + String(input) + "\" is not a valid URL");
    this.url = url;
    this.method = init.method !== undefined ? normMethod(init.method) : src ? src.method : "GET";
    this.mode = init.mode !== undefined ? String(init.mode) : src ? src.mode : "cors";
    if (!(this.mode in MODES)) throw new TypeError("Request: the mode " + this.mode + " is not supported");
    this.credentials = init.credentials !== undefined ? String(init.credentials) : src ? src.credentials : "same-origin";
    if (!(this.credentials in CREDS)) throw new TypeError("Request: the credentials mode " + this.credentials + " is not valid");
    this.cache = init.cache !== undefined ? String(init.cache) : "default";
    this.redirect = init.redirect !== undefined ? String(init.redirect) : "follow";
    this.referrer = "about:client";
    this.referrerPolicy = "";
    this.integrity = "";
    this.keepalive = !!init.keepalive;
    this.destination = "";
    this.signal = init.signal !== undefined ? init.signal : src ? src.signal : null;
    this.headers = new Headers();
    this.headers._guard = "request";
    this.headers._fill(init.headers !== undefined ? init.headers : src ? src.headers : undefined);
    var body = init.body !== undefined ? init.body : src ? src._body : null;
    if (body !== null && body !== undefined && (this.method === "GET" || this.method === "HEAD")) throw new TypeError("Request: a GET or HEAD request cannot have a body");
    var e = extractBody(body);
    this._body = e[0];
    if (e[1] && !this.headers.has("content-type")) this.headers.append("content-type", e[1]);
    this.bodyUsed = false;
  }
  clone() { if (this.bodyUsed) throw new TypeError("Request.clone: the body has been read"); return new Request(this); }
}
Object.assign(Request.prototype, BODY);

class Response {
  constructor(body, init) {
    init = init || {};
    var status = init.status === undefined ? 200 : init.status | 0;
    if (status < 200 || status > 599) throw new RangeError("Response: the status " + status + " is outside 200 to 599");
    var e = extractBody(body === undefined ? null : body);
    this.status = status;
    this.statusText = init.statusText === undefined ? "" : String(init.statusText);
    this.headers = new Headers(init.headers);
    if (e[1] && !this.headers.has("content-type")) this.headers.append("content-type", e[1]);
    this._body = e[0];
    this.bodyUsed = false;
    this.type = "default";
    this.url = "";
    this.redirected = false;
  }
  get ok() { return this.status >= 200 && this.status <= 299; }
  get body() { return null; }
  clone() {
    if (this.bodyUsed) throw new TypeError("Response.clone: the body has been read");
    var r = Object.create(Response.prototype);
    Object.assign(r, this);
    r.headers = new Headers(this.headers);
    r.headers._guard = this.headers._guard;
    return r;
  }
  static error() { var r = netResponse(0, "", "", "", null, "error", false); return r; }
  static json(data, init) { var r = new Response(JSON.stringify(data), init); r.headers.set("content-type", "application/json"); return r; }
  static redirect(url, status) {
    var abs = N.resolve(String(url));
    if (abs === null) throw new TypeError("Response.redirect: not a URL");
    var r = new Response(null, { status: status === undefined ? 302 : status });
    r.headers.set("location", abs);
    return r;
  }
}
Object.assign(Response.prototype, BODY);
function netResponse(status, statusText, url, headers, body, type, redirected) {
  var r = Object.create(Response.prototype);
  r.status = status; r.statusText = statusText; r.url = url; r.headers = headersFrom(headers); r.type = type;
  r.redirected = redirected; r._body = body; r.bodyUsed = false;
  return r;
}

/* AbortController and AbortSignal (DOM 3.3) */
class AbortSignal extends EventTarget {
  constructor() { super(); this.aborted = false; this.reason = undefined; }
  throwIfAborted() { if (this.aborted) throw this.reason; }
  static abort(reason) { var s = new AbortSignal(); abortSignal(s, reason); return s; }
  static timeout(ms) { var s = new AbortSignal(); addTimer(function () { abortSignal(s, new DOMException("the signal timed out", "TimeoutError")); }, ms, [], false); return s; }
}
function abortSignal(s, reason) {
  if (s.aborted) return;
  s.aborted = true;
  s.reason = reason === undefined ? new DOMException("the signal is aborted without reason", "AbortError") : reason;
  fire(s, "abort", false, false);
}
class AbortController {
  constructor() { this.signal = new AbortSignal(); }
  abort(reason) { abortSignal(this.signal, reason); }
}

/* the requests in flight, by the key the host gave them */
var NET = new Map();

function fetch(input, init) {
  var req;
  try { req = new Request(input, init); } catch (e) { return Promise.reject(e); }
  return new Promise(function (resolve, reject) {
    var sig = req.signal;
    if (sig && sig.aborted) { reject(sig.reason); return; }
    var key;
    try { key = N.netStart(req.method, req.url, req.headers._lines(), req._body, MODES[req.mode], CREDS[req.credentials]); }
    catch (e) { N.log(2, "fetch " + req.url + ": " + e.message); reject(new TypeError("Failed to fetch: " + e.message)); return; }
    var entry = { fetch: true, resolve: resolve, reject: reject, sig: sig, onabort: null };
    NET.set(key, entry);
    if (sig) {
      entry.onabort = function () { if (NET.get(key) === entry) { NET.delete(key); N.netCancel(key); reject(sig.reason); } };
      sig.addEventListener("abort", entry.onabort);
    }
  });
}

class ProgressEvent extends Event {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.lengthComputable = !!init.lengthComputable;
    this.loaded = +init.loaded || 0;
    this.total = +init.total || 0;
  }
}
function progress(target, type, n) { return dispatch(target, new ProgressEvent(type, { lengthComputable: n > 0, loaded: n, total: n })); }

/* XMLHttpRequest (the WHATWG XHR standard), asynchronous only: a synchronous one would stop the page while the network answers */
class XMLHttpRequestEventTarget extends EventTarget {}
class XMLHttpRequestUpload extends XMLHttpRequestEventTarget {}
class XMLHttpRequest extends XMLHttpRequestEventTarget {
  constructor() {
    super();
    this.readyState = 0; this.status = 0; this.statusText = ""; this.responseURL = ""; this.responseType = "";
    this.timeout = 0; this.withCredentials = false; this.upload = new XMLHttpRequestUpload();
    this._method = "GET"; this._url = ""; this._headers = null; this._send = false; this._key = 0; this._timer = 0;
    this._resp = null; this._body = null; this._text = null; this._json = undefined; this._error = false;
  }
  open(method, url, async) {
    if (arguments.length > 2 && !async) throw new DOMException("a synchronous XMLHttpRequest is not supported (it would block the page)", "InvalidAccessError");
    var m;
    try { m = normMethod(method); } catch (e) { throw new DOMException(e.message, String(method).toUpperCase() === "TRACE" || String(method).toUpperCase() === "CONNECT" || String(method).toUpperCase() === "TRACK" ? "SecurityError" : "SyntaxError"); }
    var abs = N.resolve(String(url));
    if (abs === null) throw new DOMException("\"" + String(url) + "\" is not a valid URL", "SyntaxError");
    this._stop();
    this._method = m; this._url = abs; this._headers = new Headers(); this._headers._guard = "request"; this._send = false;
    this.status = 0; this.statusText = ""; this.responseURL = ""; this._resp = null; this._body = null; this._text = null; this._json = undefined; this._error = false; this._blob = undefined;
    if (this.readyState !== 1) { this.readyState = 1; fire(this, "readystatechange", false, false); }
  }
  setRequestHeader(name, value) {
    if (this.readyState !== 1 || this._send) throw new DOMException("setRequestHeader: the request is not opened", "InvalidStateError");
    name = String(name);
    value = headerValue(value);
    if (!HEADER_NAME.test(name) || HEADER_BAD.test(value)) throw new DOMException("setRequestHeader: an invalid header", "SyntaxError");
    if (forbiddenHeader(name)) return;
    var cur = this._headers.get(name);
    if (cur === null) this._headers.append(name, value); else this._headers.set(name, cur + ", " + value);
  }
  send(body) {
    if (this.readyState !== 1 || this._send) throw new DOMException("send: the request is not opened", "InvalidStateError");
    if (this._method === "GET" || this._method === "HEAD") body = null;
    var e = extractBody(body === undefined ? null : body);
    if (e[1] && !this._headers.has("content-type")) this._headers.append("content-type", e[1]);
    this._send = true;
    progress(this, "loadstart", 0);
    if (this.readyState !== 1 || !this._send) return;
    var self = this;
    try { this._key = N.netStart(this._method, this._url, this._headers._lines(), e[0], 0, this.withCredentials ? 2 : 1); }
    catch (err) {
      N.log(2, "XMLHttpRequest " + this._url + ": " + err.message);
      addTimer(function () { self._fail("error"); }, 0, [], false);
      return;
    }
    NET.set(this._key, { fetch: false, xhr: this });
    if (this.timeout > 0) this._timer = addTimer(function () { if (self._key) { self._stop(); self._fail("timeout"); } }, this.timeout, [], false);
  }
  abort() {
    var busy = this._send && (this.readyState === 1 || this.readyState === 2 || this.readyState === 3);
    this._stop();
    if (busy) this._fail("abort");
    if (this.readyState === 4) this.readyState = 0;
  }
  _stop() {
    if (this._key) { NET.delete(this._key); N.netCancel(this._key); this._key = 0; }
    if (this._timer) { clearTimer(this._timer); this._timer = 0; }
  }
  _fail(kind) {
    this._key = 0;
    if (this._timer) { clearTimer(this._timer); this._timer = 0; }
    this.readyState = 4; this._send = false; this._error = true; this.status = 0; this.statusText = "";
    this._resp = null; this._body = null; this._text = null; this._json = undefined;
    fire(this, "readystatechange", false, false);
    progress(this, kind, 0);
    progress(this, "loadend", 0);
  }
  _done(status, statusText, url, headers, body, error) {
    this._key = 0;
    if (this._timer) { clearTimer(this._timer); this._timer = 0; }
    if (error !== null) { this._fail("error"); return; }
    this.status = status; this.statusText = statusText; this.responseURL = url; this._resp = headersFrom(headers); this._body = body;
    this._text = null; this._json = undefined;
    var n = body ? body.byteLength : 0;
    this.readyState = 2;
    fire(this, "readystatechange", false, false);
    if (this.readyState !== 2) return;
    this.readyState = 3;
    fire(this, "readystatechange", false, false);
    if (this.readyState !== 3) return;
    progress(this, "progress", n);
    this.readyState = 4;
    this._send = false;
    fire(this, "readystatechange", false, false);
    progress(this, "load", n);
    progress(this, "loadend", n);
  }
  _textOf() { if (this._text === null) this._text = this._body ? N.utf8Decode(this._body) : ""; return this._text; }
  get responseText() {
    if (this.responseType !== "" && this.responseType !== "text") throw new DOMException("responseText: the responseType is " + this.responseType, "InvalidStateError");
    return this.readyState < 3 || this._error ? "" : this._textOf();
  }
  get response() {
    var t = this.responseType;
    if (t === "" || t === "text") return this.readyState < 3 || this._error ? "" : this._textOf();
    if (this.readyState !== 4 || this._error) return null;
    if (t === "json") {
      if (this._json === undefined) { try { this._json = JSON.parse(this._textOf()); } catch (e) { this._json = null; } }
      return this._json;
    }
    if (t === "arraybuffer") return this._body ? this._body : new ArrayBuffer(0);
    if (t === "blob") {
      if (this._blob === undefined) this._blob = new Blob([this._body ? this._body : new ArrayBuffer(0)], { type: (this._resp && this._resp.get("content-type")) || "" });
      return this._blob;
    }
    return null;
  }
  get responseXML() { return null; }
  getResponseHeader(n) { return this._resp && !this._error ? this._resp.get(String(n)) : null; }
  getAllResponseHeaders() {
    if (!this._resp || this._error) return "";
    return this._resp._sorted().map(function (p) { return p[0] + ": " + p[1] + "\r\n"; }).join("");
  }
  overrideMimeType() {}
}
XMLHttpRequest.UNSENT = 0; XMLHttpRequest.OPENED = 1; XMLHttpRequest.HEADERS_RECEIVED = 2; XMLHttpRequest.LOADING = 3; XMLHttpRequest.DONE = 4;

/* WebSocket (the WHATWG WebSockets standard). The connection is the RFC 6455 client of libhttp on a thread of the browser (wsconn.c);
 * what protects other sites and the browser (the URL, mixed content, the subprotocols, the close code and reason, the budget) is
 * checked again in C (websocket.c), since a page can rewrite this text. The events come from the browser through api.wsEvent. */
var SOCKETS = new Map(), WSS = new WeakMap();
class CloseEvent extends Event {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.wasClean = !!init.wasClean;
    this.code = init.code === undefined ? 0 : Number(init.code) & 65535;
    this.reason = init.reason === undefined ? "" : String(init.reason);
  }
}
class MessageEvent extends Event {
  constructor(type, init) {
    super(type, init);
    init = init || {};
    this.data = init.data === undefined ? null : init.data;
    this.origin = init.origin === undefined ? "" : String(init.origin);
    this.lastEventId = init.lastEventId === undefined ? "" : String(init.lastEventId);
    this.source = init.source === undefined ? null : init.source;
    this.ports = init.ports === undefined ? [] : Array.from(init.ports);
  }
}
function wsState(ws) {
  var s = WSS.get(ws);
  if (!s) throw new TypeError("Illegal invocation: not a WebSocket");
  return s;
}
/* WebIDL [Clamp] unsigned short: clamped to 0..65535, rounded to the nearest integer, a half to the even one */
function clampShort(v) {
  var x = Number(v);
  if (x !== x) x = 0;
  x = Math.min(Math.max(x, 0), 65535);
  var f = Math.floor(x), d = x - f;
  return d > 0.5 || (d === 0.5 && f % 2 === 1) ? f + 1 : f;
}
class WebSocket extends EventTarget {
  constructor(url, protocols) {
    super();
    if (arguments.length < 1) throw new TypeError("WebSocket: a URL is needed");
    var abs = N.resolve(String(url));
    if (abs === null) throw new DOMException("WebSocket: \"" + String(url) + "\" is not a valid URL", "SyntaxError");
    var colon = abs.indexOf(":"), scheme = abs.slice(0, colon).toLowerCase();
    if (scheme === "http") scheme = "ws"; else if (scheme === "https") scheme = "wss";
    if (scheme !== "ws" && scheme !== "wss") throw new DOMException("WebSocket: the URL scheme must be ws: or wss:, not " + scheme + ":", "SyntaxError");
    if (abs.indexOf("#") >= 0) throw new DOMException("WebSocket: a WebSocket URL has no fragment", "SyntaxError");
    abs = scheme + abs.slice(colon);
    var list = [];
    if (protocols !== undefined) {
      if (protocols !== null && typeof protocols === "object" && typeof protocols[Symbol.iterator] === "function") list = Array.from(protocols, String);
      else list = [String(protocols)];
    }
    for (var i = 0; i < list.length; i++) {
      if (!HEADER_NAME.test(list[i])) throw new DOMException("WebSocket: the subprotocol \"" + list[i] + "\" is not a token", "SyntaxError");
      if (list.indexOf(list[i]) !== i) throw new DOMException("WebSocket: the subprotocol \"" + list[i] + "\" is given twice", "SyntaxError");
    }
    if (scheme === "ws" && N.info()[0].slice(0, 6).toLowerCase() === "https:")
      throw new DOMException("WebSocket: an https page may not open the insecure connection " + abs + " (mixed content): use wss:", "SecurityError");
    var id = N.wsOpen(abs, list.join(", "));
    WSS.set(this, { id: id, url: abs, state: 0, protocol: "", extensions: "", binaryType: "blob", buffered: -1, after: 0, origin: parseURL(abs).origin });
    SOCKETS.set(id, this);
  }
  get url() { return wsState(this).url; }
  get readyState() { return wsState(this).state; }
  get bufferedAmount() { var s = wsState(this); return s.buffered >= 0 ? s.buffered + s.after : N.wsBuffered(s.id); }
  get extensions() { return wsState(this).extensions; }
  get protocol() { return wsState(this).protocol; }
  get binaryType() { return wsState(this).binaryType; }
  set binaryType(v) { v = String(v); if (v === "blob" || v === "arraybuffer") wsState(this).binaryType = v; }
  send(data) {
    var s = wsState(this);
    if (arguments.length < 1) throw new TypeError("WebSocket.send: there is nothing to send");
    if (s.state === 0) throw new DOMException("WebSocket.send: the connection is not open yet", "InvalidStateError");
    var buf = null, off = 0, n = 0, text = null;
    if (data instanceof Blob) { var b = BLOBS.get(data).bytes; buf = b.buffer; off = b.byteOffset; n = b.byteLength; }
    else if (data instanceof ArrayBuffer) { buf = data; n = data.byteLength; }
    else if (ArrayBuffer.isView(data)) { buf = data.buffer; off = data.byteOffset; n = data.byteLength; }
    else text = String(data);
    if (s.buffered >= 0) { s.after += text === null ? n : N.utf8Encode(text).byteLength; return; }
    N.wsSend(s.id, text === null ? buf : text, text !== null, off, n);
  }
  close(code, reason) {
    var s = wsState(this), c = 0, r = "";
    if (code !== undefined) {
      c = clampShort(code);
      if (c !== 1000 && (c < 3000 || c > 4999)) throw new DOMException("WebSocket.close: the code " + c + " is neither 1000 nor in 3000 to 4999", "InvalidAccessError");
    }
    if (reason !== undefined) {
      r = String(reason);
      if (N.utf8Encode(r).byteLength > 123) throw new DOMException("WebSocket.close: the reason is longer than 123 bytes of UTF-8", "SyntaxError");
    }
    if (s.state === 2 || s.state === 3) return;
    if (s.state === 0) N.wsClose(s.id, -1, "");
    else N.wsClose(s.id, code === undefined ? 0 : c, code === undefined ? "" : r);
    s.state = 2;
  }
}
["open", "message", "error", "close"].forEach(function (t) {
  Object.defineProperty(WebSocket.prototype, "on" + t, { configurable: true, enumerable: true,
    get: function () { var h = wsState(this).handlers; return h && h[t] ? h[t] : null; },
    set: function (f) { var s = wsState(this); if (!s.handlers) s.handlers = Object.create(null); s.handlers[t] = typeof f === "function" || (f !== null && typeof f === "object") ? f : null; } });
});
[["CONNECTING", 0], ["OPEN", 1], ["CLOSING", 2], ["CLOSED", 3]].forEach(function (k) {
  Object.defineProperty(WebSocket, k[0], { value: k[1], enumerable: true });
  Object.defineProperty(WebSocket.prototype, k[0], { value: k[1], enumerable: true });
});
function wsEvent(id, kind, a, b, c, d, e) {
  var ws = SOCKETS.get(id);
  if (!ws) return;
  var s = WSS.get(ws);
  if (kind === 1) {
    if (s.state !== 0) return;
    s.state = 1; s.protocol = a; s.extensions = b;
    dispatch(ws, trusted(new Event("open")));
  } else if (kind === 2) {
    if (s.state !== 1) return;
    var data = b ? a : s.binaryType === "blob" ? new Blob([a]) : a;
    dispatch(ws, trusted(new MessageEvent("message", { data: data, origin: s.origin })));
  } else if (kind === 3) {
    if (s.state < 2) s.state = 2;
  } else if (kind === 4) {
    SOCKETS.delete(id);
    s.state = 3;
    s.buffered = e;
    if (d) dispatch(ws, trusted(new Event("error")));
    dispatch(ws, trusted(new CloseEvent("close", { wasClean: c, code: a, reason: b })));
  }
}

/* localStorage and sessionStorage (HTML 12.2): a Storage object whose named properties are the items */
var AREAS = new WeakMap();
class Storage {
  constructor() { illegal(); }
  get length() { return N.storage(AREAS.get(this), 0); }
  key(i) { return N.storage(AREAS.get(this), 1, i >>> 0); }
  getItem(k) { return N.storage(AREAS.get(this), 2, String(k)); }
  setItem(k, v) { N.storage(AREAS.get(this), 3, String(k), String(v)); }
  removeItem(k) { N.storage(AREAS.get(this), 4, String(k)); }
  clear() { N.storage(AREAS.get(this), 5); }
}
var STORES = [null, null];
function storageArea(area) {
  if (STORES[area]) return STORES[area];
  N.storage(area, 0);
  var p = new Proxy(Object.create(Storage.prototype), {
    get: function (t, k) {
      if (typeof k === "symbol" || k in Storage.prototype) return Reflect.get(t, k, p);
      var v = N.storage(area, 2, k);
      return v === null ? undefined : v;
    },
    set: function (t, k, v) { if (typeof k !== "symbol" && !(k in Storage.prototype)) N.storage(area, 3, k, String(v)); return true; },
    has: function (t, k) { return typeof k === "string" && (k in Storage.prototype || N.storage(area, 2, k) !== null); },
    deleteProperty: function (t, k) { if (typeof k === "string") N.storage(area, 4, k); return true; },
    ownKeys: function () { return N.storage(area, 6); },
    getOwnPropertyDescriptor: function (t, k) {
      if (typeof k !== "string" || k in Storage.prototype) return undefined;
      var v = N.storage(area, 2, k);
      return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
    }
  });
  AREAS.set(p, area);
  STORES[area] = p;
  return p;
}

/* ================================================================ the window */

/* HTML 7.2.4 the Location interface: a navigation it starts happens after the running script returns (core.c) */
class Location {
  get href() { return N.info()[0]; }
  set href(v) { N.navigate(str(v), 0); }
  assign(v) { N.navigate(str(v), 0); }
  replace(v) { N.navigate(str(v), 1); }
  reload() { N.navigate("", 2); }
  toString() { return this.href; }
  get ancestorOrigins() { return []; }
}
urlParts(Location, function (l) { return l.href; });
["protocol", "host", "hostname", "port", "pathname", "search", "hash"].forEach(function (k) {
  var get = Object.getOwnPropertyDescriptor(Location.prototype, k).get;
  Object.defineProperty(Location.prototype, k, { get: get, configurable: true, enumerable: true, set: function (v) {
    var u = new URL(this.href);
    u[k] = v;
    N.navigate(u.href, 0);
  } });
});
var LOCATION = new Location();

/* HTML 7.4.3 the History interface: the state is kept as JSON (what structured cloning keeps of plain data) */
class PopStateEvent extends Event {
  constructor(type, init) { super(type, init); this.state = init && init.state !== undefined ? init.state : null; this.hasUAVisualTransition = false; }
}
class HashChangeEvent extends Event {
  constructor(type, init) { super(type, init); init = init || {}; this.oldURL = init.oldURL === undefined ? "" : String(init.oldURL); this.newURL = init.newURL === undefined ? "" : String(init.newURL); }
}
var HSTATE = null;
function histState() {
  var i = N.historyInfo();
  if (!HSTATE || HSTATE.v !== i[2]) HSTATE = { v: i[2], value: i[1] === null ? null : JSON.parse(i[1]) };
  return HSTATE.value;
}
function histPush(data, url, replace) {
  var json;
  try { json = data === undefined ? null : JSON.stringify(data); }
  catch (e) { throw new DOMException("the state cannot be kept: " + e.message, "DataCloneError"); }
  if (json === undefined) json = null;
  if (json !== null && json.length > 1048576) throw new DOMException("the state is larger than 1 MiB", "DataCloneError");
  N.pushState(json, url === undefined || url === null ? null : str(url), replace);
}
class History {
  get length() { return N.historyInfo()[0]; }
  get state() { return histState(); }
  get scrollRestoration() { return "auto"; }
  set scrollRestoration(v) { }
  back() { N.historyGo(-1); }
  forward() { N.historyGo(1); }
  go(delta) { N.historyGo(delta | 0); }
  pushState(data, unused, url) { histPush(data, url, false); }
  replaceState(data, unused, url) { histPush(data, url, true); }
}
var HISTORY = new History();

var TIMERS = new Map();
function addTimer(fn, delay, args, repeat) {
  if (typeof fn !== "function") { var code = String(fn); fn = function () { (0, eval)(code); }; }
  var id = N.setTimer(+delay || 0, repeat);
  if (id > 0) TIMERS.set(id, { fn: fn, args: args, repeat: repeat });
  return id;
}
function clearTimer(id) { id = +id; if (TIMERS.has(id)) { TIMERS.delete(id); N.clearTimer(id); } }

var FRAMES = [], frameSeq = 0, frameTimer = 0;
function runFrames() {
  frameTimer = 0;
  var list = FRAMES, t = N.now();
  FRAMES = [];
  for (var i = 0; i < list.length; i++) if (list[i].cb) { try { list[i].cb.call(G, t); } catch (e) { N.reportError(e); } }
}

/* console.log and friends: a line each in the browser log */
function show(v, depth) {
  if (typeof v === "string") return depth ? JSON.stringify(v) : v;
  if (typeof v === "bigint") return String(v) + "n";
  if (v === null || v === undefined || typeof v === "number" || typeof v === "boolean") return Object.is(v, -0) ? "-0" : String(v);
  if (typeof v === "symbol") return v.toString();
  if (typeof v === "function") return "[Function " + (v.name || "(anonymous)") + "]";
  if (v instanceof Error) return v.name + ": " + v.message;
  if (v instanceof Element) {
    var s = "<" + N.name(v), id = N.attr(v, "id"), cl = N.attr(v, "class");
    if (id) s += " id=\"" + id + "\"";
    if (cl) s += " class=\"" + cl + "\"";
    return s + ">";
  }
  if (v instanceof Node) return "#" + N.name(v).replace("#", "");
  if (v === G) return "[Window]";
  if (depth > 2) return Array.isArray(v) ? "[Array]" : "[Object]";
  if (Array.isArray(v)) {
    var items = [];
    for (var i = 0; i < v.length && i < 100; i++) items.push(show(v[i], depth + 1));
    if (v.length > 100) items.push("... " + (v.length - 100) + " more");
    return "[" + items.join(", ") + "]";
  }
  var keys;
  try { keys = Object.keys(v); } catch (e) { return "[object]"; }
  var parts = [];
  for (var k = 0; k < keys.length && k < 50; k++) {
    var val;
    try { val = show(v[keys[k]], depth + 1); } catch (e) { val = "?"; }
    parts.push(keys[k] + ": " + val);
  }
  var tag = v.constructor && v.constructor !== Object && v.constructor.name ? v.constructor.name + " " : "";
  return tag + "{" + parts.join(", ") + "}";
}
function format(args) {
  var out = [], i = 0;
  if (typeof args[0] === "string" && args[0].indexOf("%") >= 0) {
    var f = args[0], s = "", j = 1, k = 0;
    while (k < f.length) {
      var c = f.charAt(k), d = f.charAt(k + 1);
      if (c === "%" && d === "%") { s += "%"; k += 2; continue; }
      if (c === "%" && "sdifoOjc".indexOf(d) >= 0 && d !== "") {
        if (d === "c") { j++; k += 2; continue; }
        if (j < args.length) {
          var a = args[j++];
          s += d === "s" ? (typeof a === "string" ? a : show(a, 1)) : d === "d" || d === "i" ? String(parseInt(a, 10)) : d === "f" ? String(Number(a)) : show(a, 1);
        } else s += c + d;
        k += 2;
        continue;
      }
      s += c;
      k++;
    }
    out.push(s);
    i = j;
  }
  for (; i < args.length; i++) out.push(show(args[i], 0));
  return out.length === 1 ? out[0] : out.join(" ");                  /* (one string is passed on as it is: N.log copies only the start a log keeps) */
}
var GROUP = "", COUNTS = new Map(), TIMES = new Map();
function logger(level) { return function () { var t = format(Array.prototype.slice.call(arguments)); N.log(level, GROUP ? GROUP + t : t); }; }
var console = {
  log: logger(0), info: logger(0), debug: logger(0), trace: logger(0), dir: logger(0), dirxml: logger(0), table: logger(0),
  warn: logger(1), error: logger(2),
  assert: function (cond) { if (!cond) N.log(2, GROUP + "Assertion failed" + (arguments.length > 1 ? ": " + format(Array.prototype.slice.call(arguments, 1)) : "")); },
  group: function () { if (arguments.length) N.log(0, GROUP + format(Array.prototype.slice.call(arguments))); GROUP += "  "; },
  groupEnd: function () { GROUP = GROUP.slice(2); },
  count: function (l) { l = l === undefined ? "default" : String(l); var n = (COUNTS.get(l) || 0) + 1; COUNTS.set(l, n); N.log(0, GROUP + l + ": " + n); },
  countReset: function (l) { COUNTS.delete(l === undefined ? "default" : String(l)); },
  time: function (l) { TIMES.set(l === undefined ? "default" : String(l), N.now()); },
  timeEnd: function (l) { l = l === undefined ? "default" : String(l); if (TIMES.has(l)) { N.log(0, GROUP + l + ": " + (N.now() - TIMES.get(l)).toFixed(3) + " ms"); TIMES.delete(l); } },
  timeLog: function (l) { l = l === undefined ? "default" : String(l); if (TIMES.has(l)) N.log(0, GROUP + l + ": " + (N.now() - TIMES.get(l)).toFixed(3) + " ms"); }
};
console.groupCollapsed = console.group;

var B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
function btoa(s) {
  s = String(s);
  var out = "";
  for (var i = 0; i < s.length; i += 3) {
    var a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2);
    if (a > 255 || b > 255 || c > 255) throw new DOMException("btoa: the string has characters outside Latin-1", "InvalidCharacterError");
    var n = (a << 16) | ((b | 0) << 8) | (c | 0);
    out += B64.charAt(n >> 18) + B64.charAt((n >> 12) & 63) + (i + 1 < s.length ? B64.charAt((n >> 6) & 63) : "=") + (i + 2 < s.length ? B64.charAt(n & 63) : "=");
  }
  return out;
}
function atob(s) {
  s = String(s).split(WS).join("");
  if (s.length % 4 === 0 && s.charAt(s.length - 1) === "=") s = s.slice(0, s.charAt(s.length - 2) === "=" ? -2 : -1);
  if (s.length % 4 === 1) throw new DOMException("atob: not base64", "InvalidCharacterError");
  var out = "", bits = 0, acc = 0;
  for (var i = 0; i < s.length; i++) {
    var v = B64.indexOf(s.charAt(i));
    if (v < 0) throw new DOMException("atob: not base64", "InvalidCharacterError");
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) { bits -= 8; out += String.fromCharCode((acc >> bits) & 255); }
  }
  return out;
}

function computedOf(el) {
  if (!(el instanceof Element)) throw new TypeError("getComputedStyle: the argument is not an element");
  return new Proxy({}, {
    get: function (t, k) {
      if (k === "getPropertyValue") return function (n) { return N.computed(el, String(n)); };
      if (typeof k !== "string") return undefined;
      if (k === "length") return 0;
      return N.computed(el, cssName(k));
    }
  });
}

/* matchMedia: widths and heights against the viewport, screen yes, print no, the rest no */
function mediaMatches(q) {
  q = String(q).toLowerCase();
  return q.split(",").some(function (part) {
    var ok = true, v = N.view();
    part.split(" and ").forEach(function (f) {
      f = f.trim();
      var m = new RegExp("^\\(\\s*(min|max)-(width|height)\\s*:\\s*([0-9.]+)(px|em|rem)?\\s*\\)$").exec(f);
      if (m) {
        var n = parseFloat(m[3]) * (m[4] === "em" || m[4] === "rem" ? 16 : 1), have = m[2] === "width" ? v[0] : v[1];
        if (m[1] === "min" ? have < n : have > n) ok = false;
      } else if (f === "screen" || f === "all" || f === "only screen" || f === "") { }
      else ok = false;
    });
    return ok;
  });
}

var nav = {
  userAgent: "Mozilla/5.0 (TouhouOS; x86_64) Kyouko/1.0 (Hatate, Kosuzu)", appName: "Netscape", appCodeName: "Mozilla",
  appVersion: "5.0 (TouhouOS)", product: "Gecko", vendor: "", platform: "TouhouOS x86_64", language: "en-US", languages: ["en-US", "en"],
  onLine: true, cookieEnabled: true, hardwareConcurrency: 1, maxTouchPoints: 0, doNotTrack: "1", webdriver: false,
  javaEnabled: function () { return false; }
};

expose("window", G); expose("self", G); expose("frames", G); expose("parent", G); expose("top", G);
expose("opener", null); expose("closed", false); expose("name", ""); expose("length", 0);
Object.defineProperty(G, "document", { value: DOCUMENT, enumerable: true, configurable: false, writable: false });
Object.defineProperty(G, "location", { get: function () { return LOCATION; }, set: function (v) { LOCATION.href = v; }, configurable: true });
[["innerWidth", 0], ["innerHeight", 1], ["outerWidth", 0], ["outerHeight", 1], ["scrollX", 2], ["scrollY", 3], ["pageXOffset", 2], ["pageYOffset", 3]].forEach(function (p) {
  Object.defineProperty(G, p[0], { get: function () { return N.view()[p[1]]; }, configurable: true });
});
expose("devicePixelRatio", 1);
expose("screen", { width: 1024, height: 768, availWidth: 1024, availHeight: 768, colorDepth: 24, pixelDepth: 24 });
expose("navigator", nav);
expose("history", HISTORY);
expose("console", console);
expose("performance", { now: function () { return N.now(); }, timeOrigin: Date.now() - N.now(), mark: function () {}, measure: function () {},
                        getEntriesByType: function () { return []; }, getEntriesByName: function () { return []; } });
expose("alert", function alert(m) { N.alert(arguments.length ? str(m) : ""); });
expose("confirm", function confirm(m) { return N.confirm(arguments.length ? str(m) : ""); });
expose("prompt", function prompt(m) { N.log(1, "prompt() is not supported yet: answered nothing to " + JSON.stringify(str(m))); return null; });
expose("print", function print() {});
expose("focus", function focus() {});
expose("blur", function blur() {});
expose("open", function open(u) { N.log(1, "window.open is not supported: " + str(u)); return null; });
expose("close", function close() {});
expose("stop", function stop() {});
expose("getSelection", function getSelection() { return { rangeCount: 0, isCollapsed: true, toString: function () { return ""; }, removeAllRanges: function () {}, addRange: function () {} }; });
expose("setTimeout", function setTimeout(fn, delay) { return addTimer(fn, delay, Array.prototype.slice.call(arguments, 2), false); });
expose("setInterval", function setInterval(fn, delay) { return addTimer(fn, delay, Array.prototype.slice.call(arguments, 2), true); });
expose("clearTimeout", function clearTimeout(id) { clearTimer(id); });
expose("clearInterval", function clearInterval(id) { clearTimer(id); });
expose("requestAnimationFrame", function requestAnimationFrame(cb) {
  if (typeof cb !== "function") throw new TypeError("requestAnimationFrame: the callback is not a function");
  FRAMES.push({ id: ++frameSeq, cb: cb });
  if (!frameTimer) frameTimer = addTimer(runFrames, 16, [], false);
  return frameSeq;
});
expose("cancelAnimationFrame", function cancelAnimationFrame(id) { for (var i = 0; i < FRAMES.length; i++) if (FRAMES[i].id === id) FRAMES[i].cb = null; });
expose("requestIdleCallback", function requestIdleCallback(cb) { return addTimer(function () { cb({ didTimeout: false, timeRemaining: function () { return 10; } }); }, 1, [], false); });
expose("cancelIdleCallback", function cancelIdleCallback(id) { clearTimer(id); });
expose("queueMicrotask", function queueMicrotask(cb) {
  if (typeof cb !== "function") throw new TypeError("queueMicrotask: the callback is not a function");
  Promise.resolve().then(function () { cb(); });
});
expose("btoa", btoa);
expose("atob", atob);
expose("getComputedStyle", function getComputedStyle(el) { return computedOf(el); });
expose("matchMedia", function matchMedia(q) {
  return { media: String(q), matches: mediaMatches(q), onchange: null, addListener: function () {}, removeListener: function () {},
           addEventListener: function () {}, removeEventListener: function () {} };
});
expose("scrollTo", function scrollTo(x, y) { if (x && typeof x === "object") { y = x.top; x = x.left; } var v = N.view(); N.scrollTo(x === undefined ? v[2] : +x || 0, y === undefined ? v[3] : +y || 0); });
expose("scroll", G.scrollTo);
expose("scrollBy", function scrollBy(x, y) { if (x && typeof x === "object") { y = x.top; x = x.left; } var v = N.view(); N.scrollTo(v[2] + (+x || 0), v[3] + (+y || 0)); });
expose("addEventListener", function addEventListener(t, c, o) { EventTarget.prototype.addEventListener.call(G, t, c, o); });
expose("removeEventListener", function removeEventListener(t, c, o) { EventTarget.prototype.removeEventListener.call(G, t, c, o); });
expose("dispatchEvent", function dispatchEvent(ev) { return EventTarget.prototype.dispatchEvent.call(G, ev); });
expose("Option", function Option(text, value, defaultSelected, selected) {
  var o = N.create("option");
  if (text !== undefined) N.setText(o, String(text));
  if (value !== undefined) N.setAttr(o, "value", String(value));
  if (defaultSelected) N.setAttr(o, "selected", "");
  if (selected) N.setChecked(o, true);
  return o;
});
expose("Image", function Image(w, h) {
  var i = N.create("img");
  if (w !== undefined) N.setAttr(i, "width", String(w | 0));
  if (h !== undefined) N.setAttr(i, "height", String(h | 0));
  return i;
});
expose("CSS", { escape: function (s) { return String(s).replace(new RegExp("[^a-zA-Z0-9_-]", "g"), function (c) { return "\\" + c; }); }, supports: function () { return false; } });
[EventTarget, Event, UIEvent, MouseEvent, KeyboardEvent, FocusEvent, InputEvent, CustomEvent, SubmitEvent, Node, CharacterData, Text, Comment,
 DocumentType, DocumentFragment, Document, Element, HTMLElement, HTMLInputElement, HTMLTextAreaElement, HTMLSelectElement, HTMLOptionElement,
 HTMLFormElement, HTMLAnchorElement, HTMLImageElement, HTMLButtonElement, HTMLScriptElement, HTMLLabelElement, NodeList, HTMLCollection,
 DOMTokenList, DOMRect, DOMException, Location, ValidityState, URL, URLSearchParams, MutationObserver, MutationRecord, Headers, Request, Response,
 XMLHttpRequest, XMLHttpRequestEventTarget, XMLHttpRequestUpload, ProgressEvent, AbortController, AbortSignal, FormData, TextEncoder, TextDecoder,
 Storage, History, PopStateEvent, HashChangeEvent, Blob, File, FileList, WebSocket, MessageEvent, CloseEvent].forEach(function (C) { expose(C.name, C); });
def(HTMLInputElement, { files: [function () { return inputType(this) === "file" ? filesOf(this) : null; }] });
expose("fetch", fetch);
Object.defineProperty(G, "localStorage", { get: function () { return storageArea(0); }, configurable: true, enumerable: true });
Object.defineProperty(G, "sessionStorage", { get: function () { return storageArea(1); }, configurable: true, enumerable: true });
expose("HTMLDocument", Document);

/* ================================================================ what the browser calls */

function trusted(ev) { ev.isTrusted = true; return ev; }
return {
  mouse: function (target, type, x, y, button, detail, m) {
    return dispatch(target, trusted(new MouseEvent(type, { bubbles: true, cancelable: true, view: G, clientX: x, clientY: y, button: button,
      buttons: type === "mousedown" ? 1 : 0, detail: detail, shiftKey: !!(m & 1), ctrlKey: !!(m & 2), altKey: !!(m & 4) })));
  },
  key: function (target, type, key, code, keyCode, m) {
    return dispatch(target, trusted(new KeyboardEvent(type, { bubbles: true, cancelable: true, view: G, key: key, code: code, keyCode: keyCode,
      charCode: type === "keypress" ? keyCode : 0, shiftKey: !!(m & 1), ctrlKey: !!(m & 2), altKey: !!(m & 4) })));
  },
  event: function (target, type, bubbles, cancelable) {
    var init = { bubbles: bubbles, cancelable: cancelable, view: G };
    var ev = type === "input" ? new InputEvent(type, Object.assign(init, { inputType: "insertText" })) :
             type === "focus" || type === "blur" ? new FocusEvent(type, init) :
             type === "submit" ? new SubmitEvent(type, init) : new Event(type, init);
    return dispatch(target, trusted(ev));
  },
  mutation: function (kind, target, added, removed, prev, next, attr, old) { moQueue(kind, target, added, removed, prev, next, attr, old); },
  netDone: function (key, status, statusText, url, headers, body, error, type, redirected) {
    var e = NET.get(key);
    if (!e) return;
    NET.delete(key);
    if (e.fetch) {
      if (e.sig) e.sig.removeEventListener("abort", e.onabort);
      if (error !== null) e.reject(new TypeError("Failed to fetch: " + error));
      else e.resolve(netResponse(status, statusText, url, headers, body, type, redirected));
    } else e.xhr._done(status, statusText, url, headers, body, error);
  },
  wsEvent: wsEvent,
  timer: function (id) {
    var t = TIMERS.get(id);
    if (!t) return;
    if (!t.repeat) TIMERS.delete(id);
    t.fn.apply(G, t.args);
  },
  popstate: function (json) { dispatch(G, trusted(new PopStateEvent("popstate", { state: histState() }))); },
  hashchange: function (oldURL, newURL) { dispatch(G, trusted(new HashChangeEvent("hashchange", { oldURL: oldURL, newURL: newURL }))); },
  lifecycle: function (n) {
    READY = n === 1 ? "interactive" : "complete";
    fire(DOCUMENT, "readystatechange", false, false);
    if (n === 1) dispatch(DOCUMENT, trusted(new Event("DOMContentLoaded", { bubbles: true })));
    else dispatch(G, trusted(new Event("load")));
  }
};
})
);

#endif

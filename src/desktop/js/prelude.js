/* prelude.js -- the browser objects of FarfaOS's JavaScript (window,
 * document, elements, events, timers), written in JavaScript over the few
 * native functions of js_host.c (globalThis.__n, numbers for nodes).
 * Runs once in each page's context before the page's scripts. */
(function () {
'use strict';
const N = globalThis.__n;
delete globalThis.__n;
const nodes = [];
const listeners = new Map();          /* node id -> {type: [ {fn, capture, once} ]} */
const LISTEN_BITS = { click: 1, mousedown: 1, mouseup: 1, input: 2, change: 4, submit: 8,
                      keydown: 16, keyup: 16, keypress: 16 };

function wrap(id) {
    if (id < 0 || id === undefined || id === null) return null;
    let o = nodes[id];
    if (o) return o;
    const t = N.type(id);
    if (t === 1) {
        const tag = N.tag(id), def = ceDefs.get(tag);
        if (def && !ceInert(id)) return ceMake(id, def);
        o = new (elementClass(tag))(id);
        if (tag === 'form') o = formNamed(o);
    } else {
        o = t === 3 ? new Text(id) : t === 11 ? new DocumentFragment(id) : new Comment(id);
    }
    nodes[id] = o;
    return o;
}

/* form.someName: its control of that name (or id), as browsers give it */
function formNamed(f) {
    return new Proxy(f, {
        get(t, p, r) {
            if (typeof p === 'string' && !(p in t) && p !== 'then') {
                for (const e of t.elements) if (e.getAttribute('name') === p || e.id === p) return e;
            }
            return Reflect.get(t, p, r);
        },
    });
}

/* ---- custom elements: their class's constructor runs on the node's object ---- */
const ceDefs = new Map();             /* tag -> { cls, observed: Set } */
const ceTags = new Map();             /* class -> tag */
const ceWaits = new Map();            /* tag -> [resolve] */
let ceUpgrading = null;               /* the object Node's constructor hands back */
/* a template's content is inert: its custom elements are not built, nor connected */
const ceInertRoots = new Set();       /* fragment ids: template contents */
function ceInert(id) {
    let r = id;
    for (let p = N.parent(id); p >= 0; p = N.parent(p)) {
        if (N.type(p) === 1 && N.tag(p) === 'template') return true;
        r = p;
    }
    return ceInertRoots.has(r);
}
const ceOn = new WeakSet();           /* custom elements whose connectedCallback ran last */
function ceRun(o, def) {
    ceUpgrading = o;
    try { new def.cls(); } catch (e) { reportError(e); } finally { ceUpgrading = null; }
}
function ceMake(id, def) {
    const o = Object.create(def.cls.prototype);
    Object.defineProperty(o, '__id', { value: id });
    nodes[id] = o;
    ceRun(o, def);
    return o;
}
function ceCall(o, name, ...a) {
    const f = o && o[name];
    if (typeof f === 'function') { try { f.apply(o, a); } catch (e) { reportError(e); } }
}
/* every custom element at or under id: connected (or disconnected) now */
function ceTree(id, cb) {
    if (!ceDefs.size || id < 0 || ceInert(id)) return;
    /* the elements are listed first: those a callback adds are connected by their own insertion */
    const list = [];
    const walk = (i) => {
        if (N.type(i) !== 1) return;
        const tag = N.tag(i);
        if (ceDefs.has(tag)) list.push(i);
        if (tag === 'template') return;
        for (let c = N.first(i); c >= 0; c = N.next(c)) walk(c);
    };
    walk(id);
    const on = cb === 'connectedCallback';
    for (const i of list) {
        const o = wrap(i);
        if (!o || !(o instanceof HTMLElement)) continue;
        if (on) { if (ceOn.has(o) || !connected(i)) continue; ceOn.add(o); }
        else { if (!ceOn.has(o)) continue; ceOn.delete(o); }
        ceCall(o, cb);
    }
}
const connected = (id) => { const r = N.root().html; for (let p = id; p >= 0; p = N.parent(p)) if (p === r) return true; return false; };
function ceInserted(c) {
    const id = idOf(c);
    if (id < 0 || !ceDefs.size) return;
    if (N.type(id) === 11) return;                              /* a fragment's children: done one by one */
    if (connected(id)) ceTree(id, 'connectedCallback');
}
const customElements = {
    define(name, cls, opt) {
        name = String(name).toLowerCase();
        if (!/^[a-z][a-z0-9._-]*-[a-z0-9._-]*$/.test(name)) throw new SyntaxError("Nom d'élément personnalisé invalide : " + name);
        if (ceDefs.has(name)) throw new Error('Élément déjà défini : ' + name);
        const def = { cls, observed: new Set((cls.observedAttributes || []).map((x) => String(x).toLowerCase())) };
        ceDefs.set(name, def);
        ceTags.set(cls, name);
        /* the ones already in the page: upgraded */
        for (const id of N.query(N.root().html, name, true) || []) {
            if (ceInert(id)) continue;
            let o = nodes[id];
            if (o && o instanceof cls) continue;
            if (o) { Object.setPrototypeOf(o, cls.prototype); ceRun(o, def); } else o = ceMake(id, def);
            for (const a of def.observed) { const v = N.getAttr(id, a); if (v !== null) ceCall(o, 'attributeChangedCallback', a, null, v); }
            if (connected(id) && !ceOn.has(o)) { ceOn.add(o); ceCall(o, 'connectedCallback'); }
        }
        for (const r of ceWaits.get(name) || []) r(cls);
        ceWaits.delete(name);
    },
    get(name) { const d = ceDefs.get(String(name).toLowerCase()); return d ? d.cls : undefined; },
    getName(cls) { return ceTags.get(cls) || null; },
    whenDefined(name) {
        name = String(name).toLowerCase();
        const d = ceDefs.get(name);
        if (d) return Promise.resolve(d.cls);
        return new Promise((r) => { const l = ceWaits.get(name) || []; l.push(r); ceWaits.set(name, l); });
    },
    upgrade(root) { if (root) wrap(idOf(root)); },
};
const idOf = (n) => (n && typeof n.__id === 'number') ? n.__id : -1;

/* ---- events ---- */
class Event {
    constructor(type, init) {
        init = init || {};
        this.type = String(type);
        this.bubbles = !!init.bubbles;
        this.cancelable = !!init.cancelable;
        this.defaultPrevented = false;
        this.target = null;
        this.currentTarget = null;
        this.timeStamp = Date.now();
        this.isTrusted = false;
        this._stop = false;
        this._stopNow = false;
    }
    preventDefault() { if (this.cancelable) this.defaultPrevented = true; }
    stopPropagation() { this._stop = true; }
    stopImmediatePropagation() { this._stop = true; this._stopNow = true; }
    get returnValue() { return !this.defaultPrevented; }
    set returnValue(v) { if (!v) this.preventDefault(); }
    get srcElement() { return this.target; }
    composedPath() { const p = []; for (let n = this.target; n; n = n._parentForEvents ? n._parentForEvents() : null) p.push(n); return p; }
    /* the old way: document.createEvent(name), then init*Event() */
    initEvent(type, bubbles, cancelable) { this.type = String(type); this.bubbles = !!bubbles; this.cancelable = !!cancelable; }
}
Event.NONE = 0; Event.CAPTURING_PHASE = 1; Event.AT_TARGET = 2; Event.BUBBLING_PHASE = 3;
class CustomEvent extends Event {
    constructor(type, init) { super(type, init); this.detail = init && init.detail !== undefined ? init.detail : null; }
    initCustomEvent(type, bubbles, cancelable, detail) { this.initEvent(type, bubbles, cancelable); this.detail = detail === undefined ? null : detail; }
}
class UIEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.view = init.view || null; this.detail = init.detail || 0; }
    initUIEvent(type, bubbles, cancelable, view, detail) { this.initEvent(type, bubbles, cancelable); this.view = view || null; this.detail = detail || 0; }
}
class FocusEvent extends UIEvent { constructor(type, init) { super(type, init); this.relatedTarget = (init && init.relatedTarget) || null; } }
class PopStateEvent extends Event { constructor(type, init) { super(type, init); this.state = init && init.state !== undefined ? init.state : null; } }
class HashChangeEvent extends Event { constructor(type, init) { super(type, init); init = init || {}; this.oldURL = init.oldURL || ''; this.newURL = init.newURL || ''; } }
class ErrorEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.message = init.message || ''; this.error = init.error || null;
        this.filename = init.filename || ''; this.lineno = init.lineno || 0; this.colno = init.colno || 0; }
}
class PromiseRejectionEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.promise = init.promise; this.reason = init.reason; }
}
class ProgressEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.lengthComputable = !!init.lengthComputable; this.loaded = init.loaded || 0; this.total = init.total || 0; }
}
class AnimationEvent extends Event {}
class TransitionEvent extends Event {}
class MouseEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.button = init.button || 0;
        this.clientX = init.clientX || 0; this.clientY = init.clientY || 0; }
    initMouseEvent(type, bubbles, cancelable, view, detail, sx, sy, cx, cy, ctrl, alt, shift, meta, button) {
        this.initEvent(type, bubbles, cancelable);
        this.clientX = cx || 0; this.clientY = cy || 0; this.button = button || 0;
        this.ctrlKey = !!ctrl; this.altKey = !!alt; this.shiftKey = !!shift; this.metaKey = !!meta;
    }
}
class PointerEvent extends MouseEvent {}
class WheelEvent extends MouseEvent {}
class KeyboardEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.key = init.key || ''; this.code = init.code || ''; }
}

class EventTarget {
    addEventListener(type, fn, opt) {
        if (typeof fn !== 'function' && !(fn && typeof fn.handleEvent === 'function')) return;
        const capture = typeof opt === 'boolean' ? opt : !!(opt && opt.capture);
        const once = !!(opt && typeof opt === 'object' && opt.once);
        const key = this._lkey();
        let m = listeners.get(key);
        if (!m) { m = {}; listeners.set(key, m); }
        const l = m[type] || (m[type] = []);
        if (l.some((x) => x.fn === fn && x.capture === capture)) return;
        l.push({ fn, capture, once });
        if (typeof this.__id === 'number' && LISTEN_BITS[type]) N.listen(this.__id, LISTEN_BITS[type]);
        if (this === window && LISTEN_BITS[type]) N.listen(N.root().body, LISTEN_BITS[type]);
        if (this === document && LISTEN_BITS[type]) N.listen(N.root().body, LISTEN_BITS[type]);
    }
    removeEventListener(type, fn, opt) {
        const capture = typeof opt === 'boolean' ? opt : !!(opt && opt.capture);
        const m = listeners.get(this._lkey());
        if (!m || !m[type]) return;
        m[type] = m[type].filter((x) => !(x.fn === fn && x.capture === capture));
    }
    dispatchEvent(ev) {
        ev.target = this;
        const path = [];
        for (let n = this; n; n = n._parentForEvents()) path.push(n);
        for (let i = path.length - 1; i > 0 && !ev._stop; i--) fire(path[i], ev, true);
        if (!ev._stop) fire(this, ev, null);
        if (ev.bubbles) for (let i = 1; i < path.length && !ev._stop; i++) fire(path[i], ev, false);
        return !ev.defaultPrevented;
    }
    _lkey() { return typeof this.__id === 'number' ? this.__id : this === window ? 'w' : this && this.__r ? 'x' + this.__r.html : 'd'; }
    _parentForEvents() { return null; }
}

function fire(target, ev, capture) {
    ev.currentTarget = target;
    const m = listeners.get(target._lkey());
    const l = m && m[ev.type];
    if (l) {
        for (const x of l.slice()) {
            if (capture !== null && x.capture !== capture) continue;
            if (x.once) target.removeEventListener(ev.type, x.fn, x.capture);
            try {
                const r = typeof x.fn === 'function' ? x.fn.call(target, ev) : x.fn.handleEvent(ev);
                if (r === false) ev.preventDefault();
            } catch (e) { reportError(e); }
            if (ev._stopNow) break;
        }
    }
    /* onclick="..." attributes and el.onclick = function */
    if (capture !== true) {
        const h = target['on' + ev.type];
        if (typeof h === 'function') {
            try { if (h.call(target, ev) === false) ev.preventDefault(); } catch (e) { reportError(e); }
        }
    }
}

function reportError(e) {
    const msg = e && e.stack ? String(e) + '\n' + e.stack : String(e);
    N.log(2, msg);
}

/* ---- nodes ---- */
/* The tree changes, for the methods below: never through another public
 * method, which a page (a polyfill) may have replaced with one that calls
 * back the first: removeChild -> remove -> removeChild... */
function nodeInsert(parent, c, ref) {
    const id = idOf(c);
    if (id < 0) throw new TypeError('insertBefore : pas un n\u0153ud');
    const kids = N.type(id) === 11 && ceDefs.size ? c.childNodes : null;
    if (ceDefs.size && N.type(id) !== 11 && connected(id)) ceTree(id, 'disconnectedCallback');
    N.insert(parent.__id, id, ref ? idOf(ref) : -1);
    if (kids) for (const k of kids) ceInserted(k); else ceInserted(c);
    return c;
}
function nodeRemove(n) {
    const was = ceDefs.size && connected(n.__id);
    N.remove(n.__id);
    if (was) ceTree(n.__id, 'disconnectedCallback');
}
const asNode = (x) => (typeof x === 'string' ? document.createTextNode(x) : x);
class Node extends EventTarget {
    constructor(id) {
        super();
        if (id === undefined) {
            if (ceUpgrading) { const u = ceUpgrading; ceUpgrading = null; return u; }       /* an upgrade */
            const tag = ceTags.get(new.target);                                            /* new MyElement() */
            if (tag) { id = N.create(tag); nodes[id] = this; }
        }
        Object.defineProperty(this, '__id', { value: id });
    }
    get nodeType() { return N.type(this.__id); }
    get nodeName() { const t = this.nodeType; return t === 1 ? this.tagName : t === 3 ? '#text' : t === 11 ? '#document-fragment' : '#comment'; }
    get parentNode() { const p = N.parent(this.__id); return p === N.root().html ? document.documentElement : wrap(p); }
    get parentElement() { const p = this.parentNode; return p && p.nodeType === 1 ? p : null; }
    get firstChild() { return wrap(N.first(this.__id)); }
    get lastChild() { return wrap(N.last(this.__id)); }
    get nextSibling() { return wrap(N.next(this.__id)); }
    get previousSibling() { return wrap(N.prev(this.__id)); }
    get childNodes() { const a = []; for (let c = N.first(this.__id); c >= 0; c = N.next(c)) a.push(wrap(c)); return list(a); }
    get ownerDocument() { return document; }
    get isConnected() { const r = N.root().html; for (let p = this.__id; p >= 0; p = N.parent(p)) if (p === r) return true; return false; }
    hasChildNodes() { return N.first(this.__id) >= 0; }
    get textContent() { return N.text(this.__id); }
    set textContent(v) { N.setText(this.__id, v === null || v === undefined ? '' : String(v)); }
    get nodeValue() { return this.nodeType === 1 ? null : N.text(this.__id); }
    set nodeValue(v) { if (this.nodeType !== 1) N.setText(this.__id, String(v)); }
    appendChild(c) { return nodeInsert(this, c, null); }
    insertBefore(c, ref) { return nodeInsert(this, c, ref); }
    removeChild(c) {
        if (N.parent(idOf(c)) !== this.__id) throw new Error('removeChild : pas un enfant');
        nodeRemove(c);
        return c;
    }
    replaceChild(nc, oc) {
        if (N.parent(idOf(oc)) !== this.__id) throw new Error('replaceChild : pas un enfant');
        nodeInsert(this, nc, oc);
        nodeRemove(oc);
        return oc;
    }
    remove() { if (N.parent(this.__id) >= 0) nodeRemove(this); }
    getRootNode() { let n = this; while (n.parentNode) n = n.parentNode; return n === document.documentElement ? document : n; }
    isSameNode(o) { return o === this; }
    isEqualNode(o) { return !!o && o.nodeType === this.nodeType && (o.nodeType === 1 ? o.outerHTML === this.outerHTML : o.nodeValue === this.nodeValue); }
    compareDocumentPosition(o) {
        if (o === this) return 0;
        if (this.contains(o)) return 20;                            /* contained by, following */
        if (o.contains && o.contains(this)) return 10;              /* contains, preceding */
        return 4;
    }
    normalize() {}
    append(...a) { for (const x of a) nodeInsert(this, asNode(x), null); }
    prepend(...a) { const f = wrap(N.first(this.__id)); for (const x of a) nodeInsert(this, asNode(x), f); }
    before(...a) { const p = wrap(N.parent(this.__id)); if (p) for (const x of a) nodeInsert(p, asNode(x), this); }
    after(...a) { const p = wrap(N.parent(this.__id)), n = wrap(N.next(this.__id)); if (p) for (const x of a) nodeInsert(p, asNode(x), n); }
    replaceWith(...a) {
        const p = wrap(N.parent(this.__id));
        if (!p) return;
        for (const x of a) nodeInsert(p, asNode(x), this);
        nodeRemove(this);
    }
    contains(o) { for (let p = idOf(o); p >= 0; p = N.parent(p)) if (p === this.__id) return true; return false; }
    cloneNode(deep) {
        const t = this.nodeType;
        if (t === 3) return document.createTextNode(this.nodeValue);
        if (t === 11) {
            const f = document.createDocumentFragment();
            if (deep) for (const c of this.childNodes) f.appendChild(c.cloneNode(true));
            return f;
        }
        if (t !== 1) return document.createComment(this.nodeValue);
        const e = document.createElement(this.localName);
        for (const n of N.attrNames(this.__id)) e.setAttribute(n, N.getAttr(this.__id, n));
        if (deep) e.innerHTML = this.innerHTML;
        return e;
    }
    _parentForEvents() { const p = N.parent(this.__id); return p === N.root().html ? document.documentElement : p < 0 ? (this.__id === N.root().html ? document : null) : wrap(p); }
}
class CharacterData extends Node {
    get data() { return this.nodeValue; }
    set data(v) { this.nodeValue = v === null || v === undefined ? '' : String(v); }
    get length() { return this.nodeValue.length; }
    appendData(s) { this.data = this.data + String(s); }
    insertData(o, s) { const d = this.data; this.data = d.slice(0, o) + String(s) + d.slice(o); }
    deleteData(o, n) { const d = this.data; this.data = d.slice(0, o) + d.slice(o + n); }
    replaceData(o, n, s) { const d = this.data; this.data = d.slice(0, o) + String(s) + d.slice(o + n); }
    substringData(o, n) { return this.data.substr(o, n); }
    get nextElementSibling() { let n = this.nextSibling; while (n && n.nodeType !== 1) n = n.nextSibling; return n; }
    get previousElementSibling() { let n = this.previousSibling; while (n && n.nodeType !== 1) n = n.previousSibling; return n; }
}
class Text extends CharacterData {
    get wholeText() { return this.nodeValue; }
    splitText(o) { const d = this.data, t = document.createTextNode(d.slice(o)); this.data = d.slice(0, o); this.after(t); return t; }
}
class Comment extends CharacterData {}
class ProcessingInstruction extends CharacterData { get target() { return ''; } }
class CDATASection extends Text {}
class DocumentType extends Node {}
class Attr { constructor(name, value, owner) { this.name = this.localName = this.nodeName = name; this.value = value; this.ownerElement = owner || null; } get nodeType() { return 2; } get nodeValue() { return this.value; } get specified() { return true; } }

function camelToKebab(s) { return s.replace(/[A-Z]/g, (c) => '-' + c.toLowerCase()); }
function styleMap(el) {
    const m = new Map();
    for (const part of (el.getAttribute('style') || '').split(';')) {
        const i = part.indexOf(':');
        if (i > 0) m.set(part.slice(0, i).trim().toLowerCase(), part.slice(i + 1).trim());
    }
    return m;
}
function styleWrite(el, m) {
    const s = [...m].filter(([k, v]) => v !== '' && v !== null && v !== undefined).map(([k, v]) => k + ': ' + v).join('; ');
    if (s) el.setAttribute('style', s); else el.removeAttribute('style');
}
function makeStyle(el) {
    const api = {
        setProperty(k, v) { const m = styleMap(el); m.set(String(k).toLowerCase(), v === null ? '' : String(v)); styleWrite(el, m); },
        getPropertyValue(k) { return styleMap(el).get(String(k).toLowerCase()) || ''; },
        removeProperty(k) { const m = styleMap(el); const v = m.get(k) || ''; m.delete(k); styleWrite(el, m); return v; },
        get cssText() { return el.getAttribute('style') || ''; },
        set cssText(v) { el.setAttribute('style', String(v)); },
    };
    return new Proxy(api, {
        get(t, k) { if (k in t) return t[k]; if (typeof k !== 'string') return undefined; return styleMap(el).get(camelToKebab(k)) || ''; },
        set(t, k, v) { if (k === 'cssText') { t.cssText = v; return true; } t.setProperty(camelToKebab(String(k)), v); return true; },
    });
}

class DOMTokenList {
    constructor(el, attr) { this._el = el; this._a = attr; }
    _get() { return (this._el.getAttribute(this._a) || '').split(/\s+/).filter((x) => x); }
    _set(l) { this._el.setAttribute(this._a, l.join(' ')); }
    get length() { return this._get().length; }
    get value() { return this._el.getAttribute(this._a) || ''; }
    item(i) { return this._get()[i] || null; }
    contains(c) { return this._get().includes(c); }
    add(...c) { const l = this._get(); for (const x of c) if (!l.includes(x)) l.push(x); this._set(l); }
    remove(...c) { this._set(this._get().filter((x) => !c.includes(x))); }
    toggle(c, force) {
        const has = this.contains(c);
        const want = force === undefined ? !has : !!force;
        if (want && !has) this.add(c); else if (!want && has) this.remove(c);
        return want;
    }
    replace(a, b) { const l = this._get(); const i = l.indexOf(a); if (i < 0) return false; l[i] = b; this._set(l); return true; }
    forEach(f) { this._get().forEach(f); }
    [Symbol.iterator]() { return this._get()[Symbol.iterator](); }
    toString() { return this.value; }
}

/* the lists the DOM hands out: arrays, with item() */
function list(a) { a.item = (i) => (a[i] === undefined ? null : a[i]); return a; }
class NodeList {}
class HTMLCollection {}

/* ---- walking the tree (NodeFilter, TreeWalker, NodeIterator) ---- */
const NodeFilter = {
    FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3,
    SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1, SHOW_ATTRIBUTE: 0x2, SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8,
    SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80, SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200,
    SHOW_DOCUMENT_FRAGMENT: 0x400,
};
class TreeWalker {
    constructor(root, what, filter) {
        this.root = root;
        this.whatToShow = what === undefined || what === null ? 0xFFFFFFFF : what >>> 0;
        this.filter = filter || null;
        this.currentNode = root;
    }
    _accept(n) {
        const t = n.nodeType;
        if (!(this.whatToShow & (1 << (t - 1)))) return 3;
        const f = this.filter;
        if (!f) return 1;
        const r = typeof f === 'function' ? f(n) : f.acceptNode(n);
        return r === 2 || r === 3 ? r : 1;
    }
    parentNode() {
        for (let n = this.currentNode; n && n !== this.root; ) {
            n = n.parentNode;
            if (n && this._accept(n) === 1) { this.currentNode = n; return n; }
            if (n === this.root) break;
        }
        return null;
    }
    nextNode() {
        let node = this.currentNode, r = 1;
        for (;;) {
            while (r !== 2 && node.firstChild) {
                node = node.firstChild;
                r = this._accept(node);
                if (r === 1) { this.currentNode = node; return node; }
            }
            let sib = null;
            for (let t = node; t; t = t.parentNode) {
                if (t === this.root) return null;
                sib = t.nextSibling;
                if (sib) break;
            }
            if (!sib) return null;
            node = sib;
            r = this._accept(node);
            if (r === 1) { this.currentNode = node; return node; }
        }
    }
    previousNode() {
        const all = [];
        const w = new TreeWalker(this.root, this.whatToShow, this.filter);
        for (let n = w.nextNode(); n; n = w.nextNode()) { if (n === this.currentNode) break; all.push(n); }
        const p = all.length ? all[all.length - 1] : (this.currentNode !== this.root && this._accept(this.root) === 1 ? this.root : null);
        if (p) this.currentNode = p;
        return p;
    }
    _child(last) {
        const kids = this.currentNode.childNodes;
        for (let i = 0; i < kids.length; i++) {
            const n = kids[last ? kids.length - 1 - i : i];
            if (this._accept(n) === 1) { this.currentNode = n; return n; }
        }
        return null;
    }
    firstChild() { return this._child(false); }
    lastChild() { return this._child(true); }
    _sib(next) {
        if (this.currentNode === this.root) return null;
        for (let n = next ? this.currentNode.nextSibling : this.currentNode.previousSibling; n;
             n = next ? n.nextSibling : n.previousSibling)
            if (this._accept(n) === 1) { this.currentNode = n; return n; }
        return null;
    }
    nextSibling() { return this._sib(true); }
    previousSibling() { return this._sib(false); }
}
class NodeIterator {
    constructor(root, what, filter) {
        this.root = root;
        this._w = new TreeWalker(root, what, filter && ((n) => {
            const r = typeof filter === 'function' ? filter(n) : filter.acceptNode(n);
            return r === 2 ? 3 : r;                                  /* an iterator skips, never prunes */
        }));
        this.whatToShow = this._w.whatToShow;
        this.filter = filter || null;
        this.referenceNode = root;
        this._before = true;
    }
    nextNode() {
        if (this._before) {
            this._before = false;
            if (this._w._accept(this.root) === 1 && this.referenceNode === this.root) return this.root;
        }
        this._w.currentNode = this.referenceNode;
        const n = this._w.nextNode();
        if (n) this.referenceNode = n;
        return n;
    }
    previousNode() {
        this._w.currentNode = this.referenceNode;
        const n = this._w.previousNode();
        if (n) this.referenceNode = n;
        return n;
    }
    detach() {}
}

const selWarned = new Set();
function queryAll(root, sel) {
    const r = N.query(root, String(sel), true);
    if (r === null) {                                            /* a selector FarfaOS does not read: nothing */
        if (!selWarned.has(sel) && selWarned.size < 20) { selWarned.add(sel); N.log(1, 'Sélecteur non pris en charge : ' + sel); }
        return [];
    }
    return list(r.map(wrap));
}

class Element extends Node {
    get tagName() { return N.tag(this.__id).toUpperCase(); }
    get localName() { return N.tag(this.__id); }
    get id() { return this.getAttribute('id') || ''; }
    set id(v) { this.setAttribute('id', v); }
    get className() { return this.getAttribute('class') || ''; }
    set className(v) { this.setAttribute('class', v); }
    get classList() { return new DOMTokenList(this, 'class'); }
    get style() { return makeStyle(this); }
    get dataset() {
        const el = this;
        return new Proxy({}, {
            get(t, k) { if (typeof k !== 'string') return undefined; const v = el.getAttribute('data-' + camelToKebab(k)); return v === null ? undefined : v; },
            set(t, k, v) { el.setAttribute('data-' + camelToKebab(String(k)), String(v)); return true; },
            deleteProperty(t, k) { el.removeAttribute('data-' + camelToKebab(String(k))); return true; },
        });
    }
    getAttribute(n) { return N.getAttr(this.__id, String(n).toLowerCase()); }
    setAttribute(n, v) {
        n = String(n).toLowerCase();
        const def = ceDefs.size ? ceDefs.get(N.tag(this.__id)) : null;
        const old = def && def.observed.has(n) ? N.getAttr(this.__id, n) : undefined;
        N.setAttr(this.__id, n, String(v));
        if (old !== undefined) ceCall(this, 'attributeChangedCallback', n, old, String(v));
    }
    removeAttribute(n) {
        n = String(n).toLowerCase();
        const def = ceDefs.size ? ceDefs.get(N.tag(this.__id)) : null;
        const old = def && def.observed.has(n) ? N.getAttr(this.__id, n) : undefined;
        N.removeAttr(this.__id, n);
        if (old !== undefined && old !== null) ceCall(this, 'attributeChangedCallback', n, old, null);
    }
    setAttributeNS(ns, n, v) { this.setAttribute(n, v); }
    getAttributeNS(ns, n) { return this.getAttribute(n); }
    removeAttributeNS(ns, n) { this.removeAttribute(n); }
    hasAttributeNS(ns, n) { return this.hasAttribute(n); }
    attachShadow(o) {                                            /* drawn in place: its children are the element's */
        Object.defineProperty(this, 'shadowRoot', { value: o && o.mode === 'closed' ? null : this, configurable: true });
        /* the element stands in for its shadow root: root.host and root.getElementById work on it */
        if (!(this instanceof HTMLAnchorElement)) Object.defineProperty(this, 'host', { value: this, configurable: true });
        if (!this.getElementById) Object.defineProperty(this, 'getElementById', { value: (i) => Array.from(this.querySelectorAll('[id]')).find((e) => e.id === String(i)) || null, configurable: true });
        return this;
    }
    hasAttribute(n) { return N.getAttr(this.__id, String(n).toLowerCase()) !== null; }
    getAttributeNode(n) { const v = this.getAttribute(n); return v === null ? null : new Attr(String(n).toLowerCase(), v, this); }
    getAttributeNodeNS(ns, n) { return this.getAttributeNode(n); }
    hasAttributes() { const a = N.attrNames(this.__id); return !!(a && a.length); }  /* Polymer reads ids and bindings only after it */
    toggleAttribute(n, f) { const h = this.hasAttribute(n); const w = f === undefined ? !h : !!f; if (w) this.setAttribute(n, ''); else this.removeAttribute(n); return w; }
    getAttributeNames() { return N.attrNames(this.__id); }
    get attributes() {
        /* a NamedNodeMap: indexes, length, item, getNamedItem..., iterable */
        const el = this;
        const a = N.attrNames(this.__id).map((n) => new Attr(n, N.getAttr(el.__id, n), el));
        a.item = (i) => a[i] || null;
        a.getNamedItem = (n) => a.find((x) => x.name === String(n).toLowerCase()) || null;
        a.getNamedItemNS = (ns, n) => a.getNamedItem(n);
        a.setNamedItem = (at) => { el.setAttribute(at.name, at.value); return null; };
        a.removeNamedItem = (n) => { const x = a.getNamedItem(n); el.removeAttribute(n); return x; };
        return a;
    }
    get innerHTML() { return N.html(this.__id, false); }
    set innerHTML(v) {
        N.setHtml(this.__id, v === null || v === undefined ? '' : String(v));
        if (ceDefs.size && connected(this.__id)) for (let c = N.first(this.__id); c >= 0; c = N.next(c)) ceTree(c, 'connectedCallback');
    }
    get outerHTML() { return N.html(this.__id, true); }
    set outerHTML(v) { const t = document.createElement('div'); t.innerHTML = String(v); const f = document.createDocumentFragment(); while (t.firstChild) f.appendChild(t.firstChild); this.replaceWith(f); }
    insertAdjacentHTML(pos, html) {
        const t = document.createElement('div');
        t.innerHTML = String(html);
        const f = document.createDocumentFragment();
        while (t.firstChild) f.appendChild(t.firstChild);
        this.insertAdjacentElement(pos, f);
    }
    insertAdjacentElement(pos, el) {
        pos = String(pos).toLowerCase();
        if (pos === 'beforebegin') this.before(el);
        else if (pos === 'afterbegin') this.prepend(el);
        else if (pos === 'beforeend') this.appendChild(el);
        else if (pos === 'afterend') this.after(el);
        return el;
    }
    insertAdjacentText(pos, t) { this.insertAdjacentElement(pos, document.createTextNode(t)); }
    get innerText() { return this.textContent; }
    set innerText(v) { this.textContent = v; }
    get outerText() { return this.textContent; }
    get children() { return list(this.childNodes.filter((n) => n.nodeType === 1)); }
    get childElementCount() { return this.children.length; }
    get firstElementChild() { return this.children[0] || null; }
    get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
    get nextElementSibling() { let n = this.nextSibling; while (n && n.nodeType !== 1) n = n.nextSibling; return n; }
    get previousElementSibling() { let n = this.previousSibling; while (n && n.nodeType !== 1) n = n.previousSibling; return n; }
    querySelector(s) { return queryAll(this.__id, s)[0] || null; }
    querySelectorAll(s) { return queryAll(this.__id, s); }
    getElementsByTagName(t) { return queryAll(this.__id, t === '*' ? '*' : t); }
    getElementsByClassName(c) { return queryAll(this.__id, String(c).trim().split(/\s+/).map((x) => '.' + x).join('')); }
    matches(s) { return N.matches(this.__id, String(s)); }
    closest(s) { for (let e = this; e && e.nodeType === 1; e = e.parentElement) if (e.matches(s)) return e; return null; }
    click() { this.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true })); }
    focus() {}
    blur() {}
    scrollIntoView() {}
    getBoundingClientRect() { return { x: 0, y: 0, top: 0, left: 0, right: 0, bottom: 0, width: 0, height: 0 }; }
    /* one box while in the page (no layout is exposed: its sizes are 0), none outside */
    getClientRects() { return list(this.isConnected ? [this.getBoundingClientRect()] : []); }
    get offsetWidth() { return 0; }
    get offsetHeight() { return 0; }
    get clientWidth() { return 0; }
    get clientHeight() { return 0; }
    get hidden() { return this.hasAttribute('hidden'); }
    set hidden(v) { if (v) this.setAttribute('hidden', ''); else this.removeAttribute('hidden'); }
    get title() { return this.getAttribute('title') || ''; }
    set title(v) { this.setAttribute('title', v); }
    get lang() { return this.getAttribute('lang') || ''; }
    get tabIndex() { return +(this.getAttribute('tabindex') || 0); }
    get disabled() { return this.hasAttribute('disabled'); }
    set disabled(v) { this.toggleAttribute('disabled', !!v); }
}
/* on* properties: a function set in script, or the attribute compiled */
for (const ev of ['click', 'input', 'change', 'submit', 'keydown', 'keyup', 'keypress', 'load', 'error', 'mousedown', 'mouseup']) {
    const key = 'on' + ev;
    const store = new WeakMap();
    Object.defineProperty(Element.prototype, key, {
        get() {
            if (store.has(this)) return store.get(this);
            const code = this.getAttribute(key);
            if (code === null) return null;
            try { const f = new Function('event', code); store.set(this, f); return f; } catch (e) { reportError(e); return null; }
        },
        set(f) { store.set(this, typeof f === 'function' ? f : null); if (LISTEN_BITS[ev]) N.listen(this.__id, LISTEN_BITS[ev]); },
        configurable: true,
    });
}

class HTMLElement extends Element {}
class HTMLAnchorElement extends HTMLElement {
    get href() { const h = this.getAttribute('href'); return h === null ? '' : N.resolve(h); }
    set href(v) { this.setAttribute('href', v); }
}
class HTMLImageElement extends HTMLElement {
    get src() { const h = this.getAttribute('src'); return h === null ? '' : N.resolve(h); }
    set src(v) { this.setAttribute('src', v); }
    get alt() { return this.getAttribute('alt') || ''; }
    set alt(v) { this.setAttribute('alt', v); }
    get complete() { return true; }
    get naturalWidth() { return +(this.getAttribute('width') || 0); }
}
class HTMLInputElement extends HTMLElement {
    get value() { const v = this.getAttribute('value'); if (v !== null) return v; return this.type === 'checkbox' || this.type === 'radio' ? 'on' : ''; }
    set value(v) { this.setAttribute('value', v === null ? '' : String(v)); }
    get type() { return (this.getAttribute('type') || 'text').toLowerCase(); }
    set type(v) { this.setAttribute('type', v); }
    get name() { return this.getAttribute('name') || ''; }
    set name(v) { this.setAttribute('name', v); }
    get checked() { return this.hasAttribute('checked'); }
    set checked(v) {
        if (v && this.type === 'radio' && this.name) {
            for (const o of document.querySelectorAll('input[name="' + this.name + '"]')) if (o !== this) o.removeAttribute('checked');
        }
        this.toggleAttribute('checked', !!v);
    }
    get placeholder() { return this.getAttribute('placeholder') || ''; }
    set placeholder(v) { this.setAttribute('placeholder', v); }
    get form() { return this.closest('form'); }
    select() {}
}
class HTMLTextAreaElement extends HTMLElement {
    get value() { return this.textContent; }
    set value(v) { this.textContent = v === null ? '' : String(v); }
    get name() { return this.getAttribute('name') || ''; }
    get form() { return this.closest('form'); }
}
class HTMLSelectElement extends HTMLElement {
    get options() { return this.querySelectorAll('option'); }
    get selectedIndex() { const o = this.options; for (let i = 0; i < o.length; i++) if (o[i].selected) return i; return o.length ? 0 : -1; }
    set selectedIndex(i) { const o = this.options; o.forEach((x, k) => x.selected = k === i); }
    get value() { const o = this.options[this.selectedIndex]; return o ? o.value : ''; }
    set value(v) { this.options.forEach((x) => x.selected = x.value === String(v)); }
    get name() { return this.getAttribute('name') || ''; }
    get form() { return this.closest('form'); }
}
class HTMLOptionElement extends HTMLElement {
    get value() { const v = this.getAttribute('value'); return v === null ? this.textContent : v; }
    set value(v) { this.setAttribute('value', v); }
    get text() { return this.textContent; }
    set text(v) { this.textContent = v; }
    get selected() { return this.hasAttribute('selected'); }
    set selected(v) { this.toggleAttribute('selected', !!v); }
}
class HTMLButtonElement extends HTMLElement {
    get type() { return (this.getAttribute('type') || 'submit').toLowerCase(); }
    get form() { return this.closest('form'); }
    get value() { return this.getAttribute('value') || ''; }
}
class HTMLFormElement extends HTMLElement {
    get elements() {                                             /* also by name and id: form.elements.email */
        const a = this.querySelectorAll('input, select, textarea, button, fieldset, output, object');
        for (const e of a) {
            for (const k of [e.id, e.getAttribute('name')])
                if (k && !(k in a) && !/^\d+$/.test(k)) Object.defineProperty(a, k, { value: e, configurable: true });
        }
        a.namedItem = (n) => a[n] || null;
        return a;
    }
    get action() { return N.resolve(this.getAttribute('action') || ''); }
    set action(v) { this.setAttribute('action', v); }
    get method() { return (this.getAttribute('method') || 'get').toLowerCase(); }
    reset() {}
    submit() {
        const q = [];
        for (const e of this.elements) {
            const n = e.getAttribute('name');
            if (!n || e.disabled) continue;
            const t = e.localName === 'input' ? e.type : e.localName;
            if ((t === 'checkbox' || t === 'radio') && !e.checked) continue;
            if (t === 'submit' || t === 'button' || t === 'reset' || t === 'image') continue;
            q.push(encodeURIComponent(n) + '=' + encodeURIComponent(e.value));
        }
        const a = this.action.split('#')[0].split('?')[0];
        N.navigate(a + '?' + q.join('&'));
    }
    requestSubmit() { if (this.dispatchEvent(new Event('submit', { bubbles: true, cancelable: true }))) this.submit(); }
}
class HTMLCanvasElement extends HTMLElement { getContext() { return null; } toDataURL() { return 'data:,'; } }
class HTMLTemplateElement extends HTMLElement {
    get content() {                                              /* its children, as a fragment (made once) */
        if (!this.__content) {
            const f = document.createDocumentFragment();
            ceInertRoots.add(f.__id);
            /* a copy parsed in a scratch element and moved over natively: its custom elements are not built */
            const tmp = N.create('div');
            N.setHtml(tmp, N.html(this.__id, false));
            for (let c = N.first(tmp); c >= 0; c = N.first(tmp)) N.insert(f.__id, c, -1);
            Object.defineProperty(this, '__content', { value: f });
        }
        return this.__content;
    }
}
class HTMLMediaElement extends HTMLElement {
    play() { return Promise.resolve(); }
    pause() {}
    load() {}
    canPlayType(t) { return /mp4|avc1|mp4a/.test(String(t)) ? 'maybe' : ''; }
    get paused() { return true; }
    get currentTime() { return 0; }
    set currentTime(v) {}
    get duration() { return NaN; }
    get src() { const h = this.getAttribute('src'); return h === null ? '' : N.resolve(h); }
    set src(v) { this.setAttribute('src', v); }
}
class HTMLVideoElement extends HTMLMediaElement {}
class HTMLAudioElement extends HTMLMediaElement {}
class HTMLScriptElement extends HTMLElement {
    get src() { const h = this.getAttribute('src'); return h === null ? '' : N.resolve(h); }
    set src(v) { this.setAttribute('src', v); }
    get type() { return this.getAttribute('type') || ''; }
    set type(v) { this.setAttribute('type', v); }
    get async() { return this.hasAttribute('async'); }
    set async(v) { this.toggleAttribute('async', !!v); }
    get defer() { return this.hasAttribute('defer'); }
    get text() { return this.textContent; }
    set text(v) { this.textContent = v; }
    get nonce() { return this.getAttribute('nonce') || ''; }
}
class HTMLStyleElement extends HTMLElement { get sheet() { return null; } }
class HTMLLinkElement extends HTMLElement {
    get href() { const h = this.getAttribute('href'); return h === null ? '' : N.resolve(h); }
    set href(v) { this.setAttribute('href', v); }
    get rel() { return this.getAttribute('rel') || ''; }
    set rel(v) { this.setAttribute('rel', v); }
    get relList() { return new DOMTokenList(this, 'rel'); }
    get as() { return this.getAttribute('as') || ''; }
    get sheet() { return null; }
}
class HTMLDivElement extends HTMLElement {}
class HTMLSpanElement extends HTMLElement {}
class HTMLIFrameElement extends HTMLElement { get contentWindow() { return null; } get contentDocument() { return null; } }
class HTMLUnknownElement extends HTMLElement {}
class SVGElement extends Element {}
class ShadowRoot extends Node {}
class HTMLSlotElement extends HTMLElement { assignedNodes() { return []; } assignedElements() { return []; } }
class DocumentFragment extends Node {
    querySelector(s) { return queryAll(this.__id, s)[0] || null; }
    querySelectorAll(s) { return queryAll(this.__id, s); }
    get children() { return this.childNodes.filter((n) => n.nodeType === 1); }
    getElementById(i) { return this.querySelector('#' + i); }
}
const TAGS = { a: HTMLAnchorElement, img: HTMLImageElement, input: HTMLInputElement, textarea: HTMLTextAreaElement,
               select: HTMLSelectElement, option: HTMLOptionElement, button: HTMLButtonElement, form: HTMLFormElement,
               canvas: HTMLCanvasElement, template: HTMLTemplateElement, video: HTMLVideoElement,
               audio: HTMLAudioElement, script: HTMLScriptElement, style: HTMLStyleElement, link: HTMLLinkElement,
               div: HTMLDivElement, span: HTMLSpanElement, iframe: HTMLIFrameElement };
function elementClass(tag) { return TAGS[tag] || HTMLElement; }

/* ---- document ---- */
class Document extends EventTarget {
    get _r() { return this.__r || N.root(); }               /* the main page's, or a made document's */
    get documentElement() { return wrap(this._r.html); }
    get firstChild() { return this.documentElement; }
    get lastChild() { return this.documentElement; }
    get childNodes() { return list([this.documentElement]); }
    get children() { return list([this.documentElement]); }
    get firstElementChild() { return this.documentElement; }
    get parentNode() { return null; }
    get parentElement() { return null; }
    get nextSibling() { return null; }
    get previousSibling() { return null; }
    get nodeName() { return '#document'; }
    get ownerDocument() { return null; }
    get isConnected() { return true; }
    hasChildNodes() { return true; }
    contains(o) { return o === this || this.documentElement.contains(o); }
    getRootNode() { return this; }
    get head() { return wrap(this._r.head); }
    get body() { return wrap(this._r.body); }
    get implementation() { return implementation; }
    get nodeType() { return 9; }
    get readyState() { return N.ready(); }
    get title() { const t = this.querySelector('title'); return t ? t.textContent.trim() : ''; }
    set title(v) { let t = this.querySelector('title'); if (!t) { t = this.createElement('title'); this.head.appendChild(t); } t.textContent = v; }
    get URL() { return N.url(); }
    get documentURI() { return N.url(); }
    get location() { return location; }
    set location(v) { location.href = v; }
    get referrer() { return ''; }
    /* the system's jar (shared with the requests) on http(s) pages; a page's own list elsewhere */
    get cookie() { const c = N.cookie(); return c === null ? cookieJar : c; }
    set cookie(v) {
        if (N.setCookie(String(v))) return;
        if (/^https?:/.test(N.url())) return;                  /* refused (HttpOnly, wrong domain...) */
        const p = String(v).split(';')[0];
        cookieJar = cookieJar ? cookieJar + '; ' + p : p;
    }
    get defaultView() { return window; }
    get activeElement() { return this.body; }
    get characterSet() { return 'UTF-8'; }
    get compatMode() { return 'CSS1Compat'; }
    get hidden() { return false; }
    get visibilityState() { return 'visible'; }
    get forms() { return this.querySelectorAll('form'); }
    get images() { return this.querySelectorAll('img'); }
    get links() { return this.querySelectorAll('a[href]'); }
    get scripts() { return this.querySelectorAll('script'); }
    createElement(t) { return wrap(N.create(String(t).toLowerCase())); }
    createElementNS(ns, t) { return this.createElement(t); }
    createTextNode(s) { return wrap(N.createText(String(s))); }
    createComment(s) { return wrap(N.createText(s === undefined ? '' : String(s), true)); }
    createDocumentFragment() { return wrap(N.createFragment()); }
    importNode(n, deep) { return n.cloneNode(!!deep); }
    adoptNode(n) { if (n.parentNode) n.remove(); return n; }
    createTreeWalker(root, what, filter) { return new TreeWalker(root, what, filter); }
    createNodeIterator(root, what, filter) { return new NodeIterator(root, what, filter); }
    createRange() { return new Range(); }
    /* no hit-testing of the layout from scripts: nothing is found under a point */
    elementFromPoint() { return null; }
    elementsFromPoint() { return []; }
    caretRangeFromPoint() { return null; }
    getSelection() { return selection; }
    get doctype() { return null; }
    get currentScript() { return wrap(N.cur()); }
    get fonts() { return { ready: Promise.resolve(), add() {}, check: () => true, load: () => Promise.resolve([]) }; }
    createEvent(t) {
        const k = String(t).toLowerCase().replace(/s$/, '');
        const C = { customevent: CustomEvent, mouseevent: MouseEvent, keyboardevent: KeyboardEvent, uievent: UIEvent,
                    focusevent: FocusEvent, messageevent: MessageEvent, popstateevent: PopStateEvent,
                    hashchangeevent: HashChangeEvent, errorevent: ErrorEvent, htmlevent: Event }[k] || Event;
        return new C('');
    }
    getElementById(i) {
        if (!this.__r) return wrap(N.byId(String(i)));
        return queryAll(this.__r.html, '[id="' + String(i).replace(/["\\]/g, '\\$&') + '"]')[0] || null;
    }
    querySelector(s) { return queryAll(this._r.html, s)[0] || (N.matches(this._r.html, s) ? this.documentElement : null); }
    querySelectorAll(s) { return queryAll(this._r.html, s); }
    getElementsByTagName(t) { return queryAll(this._r.html, t); }
    getElementsByClassName(c) { return this.documentElement.getElementsByClassName(c); }
    getElementsByName(n) { return queryAll(this._r.html, '[name="' + n + '"]'); }
    write(...s) { N.write(s.join('')); }
    writeln(...s) { N.write(s.join('') + '\n'); }
    open() { return this; }
    close() {}
    hasFocus() { return true; }
    _parentForEvents() { return this.__r ? null : window; }
}
let cookieJar = '';

/* ---- timers ---- */
const timers = new Map();
let timerSeq = 1;
function setTimer(fn, ms, args, repeat) {
    if (typeof fn === 'string') { const code = fn; fn = () => (0, eval)(code); }
    if (typeof fn !== 'function') return 0;
    const id = timerSeq++;
    ms = Math.max(0, +ms || 0);
    timers.set(id, { fn, args, repeat, ms });
    N.setTimer(id, ms);
    return id;
}
globalThis.setTimeout = (fn, ms, ...a) => setTimer(fn, ms, a, false);
globalThis.setInterval = (fn, ms, ...a) => setTimer(fn, Math.max(10, +ms || 0), a, true);
globalThis.clearTimeout = globalThis.clearInterval = (id) => { if (timers.delete(id)) N.clearTimer(id); };
globalThis.requestAnimationFrame = (fn) => setTimer(() => fn(Date.now()), 16, [], false);
globalThis.cancelAnimationFrame = globalThis.clearTimeout;
globalThis.queueMicrotask = (fn) => Promise.resolve().then(fn);
globalThis.requestIdleCallback = (fn) => setTimer(() => fn({ timeRemaining: () => 10, didTimeout: false }), 1, [], false);

/* ---- document.implementation: documents of their own (not shown, no scripts) ---- */
const implementation = {
    createHTMLDocument(title) {
        const html = N.create('html'), head = N.create('head'), body = N.create('body');
        N.insert(html, head, -1);
        N.insert(html, body, -1);
        if (title !== undefined) { const t = N.create('title'); N.insert(head, t, -1); N.insert(t, N.createText(String(title)), -1); }
        const d = new HTMLDocument();
        Object.defineProperty(d, '__r', { value: { html, head, body } });
        return d;
    },
    createDocument() { return this.createHTMLDocument(); },
    createDocumentType(name) { return { nodeType: 10, name: String(name), publicId: '', systemId: '' }; },
    hasFeature() { return true; },
};

/* ---- URL, URLSearchParams ---- */
const encQ = (s) => encodeURIComponent(s).replace(/%20/g, '+');
const decQ = (s) => { try { return decodeURIComponent(String(s).replace(/\+/g, ' ')); } catch (e) { return String(s); } };
class URLSearchParams {
    constructor(init) {
        this._l = [];
        this._u = null;
        if (init === undefined || init === null) return;
        if (init instanceof URLSearchParams) { this._l = init._l.map((p) => p.slice()); return; }
        if (typeof init === 'object') {
            if (typeof init[Symbol.iterator] === 'function') { for (const [k, v] of init) this._l.push([String(k), String(v)]); }
            else for (const k of Object.keys(init)) this._l.push([k, String(init[k])]);
            return;
        }
        this._parse(String(init));
    }
    _parse(s) {
        this._l = [];
        if (s[0] === '?') s = s.slice(1);
        for (const part of s.split('&')) {
            if (!part) continue;
            const i = part.indexOf('=');
            this._l.push(i < 0 ? [decQ(part), ''] : [decQ(part.slice(0, i)), decQ(part.slice(i + 1))]);
        }
    }
    _sync() { if (this._u) this._u._search = this._l.length ? '?' + this.toString() : ''; }
    append(k, v) { this._l.push([String(k), String(v)]); this._sync(); }
    set(k, v) {
        k = String(k);
        const i = this._l.findIndex((p) => p[0] === k);
        if (i < 0) this._l.push([k, String(v)]);
        else { this._l[i][1] = String(v); this._l = this._l.filter((p, j) => j <= i || p[0] !== k); }
        this._sync();
    }
    get(k) { const p = this._l.find((x) => x[0] === String(k)); return p ? p[1] : null; }
    getAll(k) { return this._l.filter((x) => x[0] === String(k)).map((x) => x[1]); }
    has(k) { return this._l.some((x) => x[0] === String(k)); }
    delete(k) { this._l = this._l.filter((x) => x[0] !== String(k)); this._sync(); }
    sort() { this._l.sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0)); this._sync(); }
    forEach(cb, t) { for (const [k, v] of this._l) cb.call(t, v, k, this); }
    entries() { return this._l.map((p) => [p[0], p[1]])[Symbol.iterator](); }
    keys() { return this._l.map((p) => p[0])[Symbol.iterator](); }
    values() { return this._l.map((p) => p[1])[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    get size() { return this._l.length; }
    toString() { return this._l.map((p) => encQ(p[0]) + '=' + encQ(p[1])).join('&'); }
}
function normPath(p) {
    const out = [];
    for (const seg of p.split('/')) {
        if (seg === '..') { if (out.length > 1) out.pop(); }
        else if (seg !== '.') out.push(seg);
    }
    let r = out.join('/');
    if (/\/\.\.?$/.test(p)) r += '/';
    return r[0] === '/' ? r : '/' + r;
}
class URL {
    constructor(u, base) {
        u = String(u).trim();
        let m = /^([a-zA-Z][a-zA-Z0-9+.-]*:)(.*)$/.exec(u);
        if (!m) {
            if (base === undefined) throw new TypeError('Adresse invalide : ' + u);
            const b = base instanceof URL ? base : new URL(String(base));
            if (u.startsWith('//')) u = b.protocol + u;
            else if (u[0] === '/') u = b.origin + u;
            else if (u[0] === '?') u = b.origin + b.pathname + u;
            else if (u[0] === '#') u = b.origin + b.pathname + b.search + u;
            else if (u === '') u = b.origin + b.pathname + b.search;
            else u = b.origin + b.pathname.replace(/[^/]*$/, '') + u;
            m = /^([a-zA-Z][a-zA-Z0-9+.-]*:)(.*)$/.exec(u);
        }
        this._protocol = m[1].toLowerCase();
        let rest = m[2];
        this._host = '';
        this._user = '';
        this._pass = '';
        const special = /^(https?|ftp|wss?|file):$/.test(this._protocol);
        if (rest.startsWith('//')) {
            rest = rest.slice(2);
            const e = rest.search(/[/?#]/);
            let auth = e < 0 ? rest : rest.slice(0, e);
            rest = e < 0 ? '' : rest.slice(e);
            const at = auth.lastIndexOf('@');
            if (at >= 0) { const up = auth.slice(0, at).split(':'); this._user = up[0]; this._pass = up[1] || ''; auth = auth.slice(at + 1); }
            this._host = auth.toLowerCase();
            if ((this._protocol === 'http:' && this._host.endsWith(':80')) || (this._protocol === 'https:' && this._host.endsWith(':443')))
                this._host = this._host.replace(/:\d+$/, '');
        } else if (special && this._protocol !== 'file:') {
            throw new TypeError('Adresse invalide : ' + u);
        }
        const h = rest.indexOf('#');
        this._hash = h >= 0 ? rest.slice(h) : '';
        if (h >= 0) rest = rest.slice(0, h);
        const q = rest.indexOf('?');
        this._search = q >= 0 ? rest.slice(q) : '';
        if (this._search === '?') this._search = '';
        if (q >= 0) rest = rest.slice(0, q);
        this._path = special ? normPath(rest || '/') : rest;
        this._sp = null;
    }
    get protocol() { return this._protocol; }
    set protocol(v) { this._protocol = String(v).replace(/:?$/, ':').toLowerCase(); }
    get host() { return this._host; }
    set host(v) { this._host = String(v).toLowerCase(); }
    get hostname() { return this._host.replace(/:\d+$/, ''); }
    set hostname(v) { const p = this.port; this._host = String(v).toLowerCase() + (p ? ':' + p : ''); }
    get port() { const m = /:(\d+)$/.exec(this._host); return m ? m[1] : ''; }
    set port(v) { this._host = this.hostname + (v === '' ? '' : ':' + v); }
    get pathname() { return this._path; }
    set pathname(v) { v = String(v); this._path = v[0] === '/' ? v : '/' + v; }
    get search() { return this._search; }
    set search(v) { v = String(v); this._search = v && v !== '?' ? (v[0] === '?' ? v : '?' + v) : ''; if (this._sp) this._sp._parse(this._search); }
    get hash() { return this._hash; }
    set hash(v) { v = String(v); this._hash = v && v !== '#' ? (v[0] === '#' ? v : '#' + v) : ''; }
    get username() { return this._user; }
    get password() { return this._pass; }
    get origin() { return this._host ? this._protocol + '//' + this._host : 'null'; }
    get searchParams() {
        if (!this._sp) { this._sp = new URLSearchParams(this._search); this._sp._u = this; }
        return this._sp;
    }
    get href() {
        const auth = this._user ? this._user + (this._pass ? ':' + this._pass : '') + '@' : '';
        return this._protocol + (this._host || this._protocol === 'file:' ? '//' + auth + this._host : '') + this._path + this._search + this._hash;
    }
    set href(v) { const n = new URL(v); Object.assign(this, n); this._sp = null; }
    toString() { return this.href; }
    toJSON() { return this.href; }
    static canParse(u, b) { try { new URL(u, b); return true; } catch (e) { return false; } }
    static createObjectURL(b) { const id = 'blob:' + location.origin + '/' + (blobSeq++); blobs.set(id, b); return id; }
    static revokeObjectURL(id) { blobs.delete(id); }
}
let blobSeq = 1;
const blobs = new Map();

/* ---- text and bytes: TextEncoder, TextDecoder, atob, btoa, Blob, FormData ---- */
class TextEncoder {
    get encoding() { return 'utf-8'; }
    encode(s) {
        s = s === undefined ? '' : String(s);
        const out = [];
        for (let i = 0; i < s.length; i++) {
            let c = s.charCodeAt(i);
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.length) {
                const d = s.charCodeAt(i + 1);
                if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
            }
            if (c < 0x80) out.push(c);
            else if (c < 0x800) out.push(0xC0 | (c >> 6), 0x80 | (c & 63));
            else if (c < 0x10000) out.push(0xE0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
            else out.push(0xF0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
        }
        return new Uint8Array(out);
    }
}
class TextDecoder {
    constructor(label) { this.encoding = String(label || 'utf-8').toLowerCase(); }
    decode(b) {
        if (b === undefined) return '';
        const u = b instanceof ArrayBuffer ? new Uint8Array(b) : new Uint8Array(b.buffer || b, b.byteOffset || 0, b.byteLength !== undefined ? b.byteLength : b.length);
        if (this.encoding !== 'utf-8' && this.encoding !== 'utf8') { let s = ''; for (const x of u) s += String.fromCharCode(x); return s; }
        let s = '';
        for (let i = 0; i < u.length; ) {
            const c = u[i++];
            let cp = c;
            if (c >= 0xF0 && i + 2 < u.length + 1) { cp = ((c & 7) << 18) | ((u[i] & 63) << 12) | ((u[i + 1] & 63) << 6) | (u[i + 2] & 63); i += 3; }
            else if (c >= 0xE0) { cp = ((c & 15) << 12) | ((u[i] & 63) << 6) | (u[i + 1] & 63); i += 2; }
            else if (c >= 0xC0) { cp = ((c & 31) << 6) | (u[i] & 63); i += 1; }
            s += String.fromCodePoint(cp > 0x10FFFF ? 0xFFFD : cp);
        }
        return s;
    }
}
const B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
function btoa(s) {
    s = String(s);
    let o = '';
    for (let i = 0; i < s.length; i += 3) {
        const a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2);
        if (a > 255 || b > 255 || c > 255) throw new DOMException('Caractère hors Latin-1', 'InvalidCharacterError');
        const n = (a << 16) | ((b || 0) << 8) | (c || 0);
        o += B64[n >> 18] + B64[(n >> 12) & 63] + (i + 1 < s.length ? B64[(n >> 6) & 63] : '=') + (i + 2 < s.length ? B64[n & 63] : '=');
    }
    return o;
}
function atob(s) {
    s = String(s).replace(/[\s=]/g, '');
    let o = '';
    for (let i = 0; i < s.length; i += 4) {
        const n = (B64.indexOf(s[i]) << 18) | (B64.indexOf(s[i + 1]) << 12) | ((B64.indexOf(s[i + 2]) & 63) << 6) | (B64.indexOf(s[i + 3]) & 63);
        o += String.fromCharCode(n >> 16);
        if (i + 2 < s.length) o += String.fromCharCode((n >> 8) & 255);
        if (i + 3 < s.length) o += String.fromCharCode(n & 255);
    }
    return o;
}
class DOMException extends Error {
    constructor(message, name) { super(message === undefined ? '' : String(message)); this.name = name || 'Error'; }
}
class Blob {
    constructor(parts, opt) {
        this._t = (parts || []).map((p) => (typeof p === 'string' ? p : p instanceof Blob ? p._t : ArrayBuffer.isView(p) || p instanceof ArrayBuffer ? new TextDecoder('latin1').decode(p) : String(p))).join('');
        this.type = (opt && opt.type) || '';
    }
    get size() { return this._t.length; }
    text() { return Promise.resolve(this._t); }
    arrayBuffer() { return Promise.resolve(new TextEncoder().encode(this._t).buffer); }
    slice(a, b, t) { return new Blob([this._t.slice(a, b)], { type: t || this.type }); }
}
class File extends Blob { constructor(parts, name, opt) { super(parts, opt); this.name = String(name); this.lastModified = Date.now(); } }
class FormData {
    constructor() { this._l = []; }
    append(k, v) { this._l.push([String(k), v]); }
    set(k, v) { this.delete(k); this.append(k, v); }
    get(k) { const p = this._l.find((x) => x[0] === String(k)); return p ? p[1] : null; }
    getAll(k) { return this._l.filter((x) => x[0] === String(k)).map((x) => x[1]); }
    has(k) { return this._l.some((x) => x[0] === String(k)); }
    delete(k) { this._l = this._l.filter((x) => x[0] !== String(k)); }
    entries() { return this._l[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    forEach(cb, t) { for (const [k, v] of this._l) cb.call(t, v, k, this); }
}
const crypto = {
    getRandomValues(a) { for (let i = 0; i < a.length; i++) a[i] = Math.floor(Math.random() * 4294967296); return a; },
    randomUUID() {
        const h = '0123456789abcdef';
        let s = '';
        for (let i = 0; i < 36; i++) s += i === 8 || i === 13 || i === 18 || i === 23 ? '-' : i === 14 ? '4' : h[i === 19 ? 8 + Math.floor(Math.random() * 4) : Math.floor(Math.random() * 16)];
        return s;
    },
};

/* ---- the network: fetch, XMLHttpRequest (N.http: the request is made when the timer fires) ---- */
class Headers {
    constructor(init) {
        this._m = new Map();
        if (!init) return;
        if (init instanceof Headers) init.forEach((v, k) => this.append(k, v));
        else if (typeof init[Symbol.iterator] === 'function') for (const [k, v] of init) this.append(k, v);
        else for (const k of Object.keys(init)) this.append(k, init[k]);
    }
    append(k, v) { k = String(k).toLowerCase(); const o = this._m.get(k); this._m.set(k, o === undefined ? String(v) : o + ', ' + v); }
    set(k, v) { this._m.set(String(k).toLowerCase(), String(v)); }
    get(k) { const v = this._m.get(String(k).toLowerCase()); return v === undefined ? null : v; }
    has(k) { return this._m.has(String(k).toLowerCase()); }
    delete(k) { this._m.delete(String(k).toLowerCase()); }
    forEach(cb, t) { for (const [k, v] of this._m) cb.call(t, v, k, this); }
    entries() { return this._m.entries(); }
    keys() { return this._m.keys(); }
    values() { return this._m.values(); }
    [Symbol.iterator]() { return this._m.entries(); }
}
function bodyText(b, h) {                                /* a request body as text (and its type) */
    if (b === undefined || b === null) return null;
    if (typeof b === 'string') return b;
    if (b instanceof URLSearchParams) { if (h && !h.has('content-type')) h.set('content-type', 'application/x-www-form-urlencoded;charset=UTF-8'); return b.toString(); }
    if (b instanceof FormData) {
        if (h && !h.has('content-type')) h.set('content-type', 'application/x-www-form-urlencoded;charset=UTF-8');
        return b._l.map((p) => encQ(p[0]) + '=' + encQ(typeof p[1] === 'string' ? p[1] : p[1] instanceof Blob ? p[1]._t : String(p[1]))).join('&');
    }
    if (b instanceof Blob) return b._t;
    if (b instanceof ArrayBuffer || ArrayBuffer.isView(b)) return new TextDecoder().decode(b);
    return String(b);
}
class Response {
    constructor(body, init) {
        init = init || {};
        this._t = body === undefined || body === null ? '' : typeof body === 'string' ? body : bodyText(body, null);
        this.status = init.status === undefined ? 200 : init.status;
        this.statusText = init.statusText || '';
        this.headers = init.headers instanceof Headers ? init.headers : new Headers(init.headers);
        this.ok = this.status >= 200 && this.status < 300;
        this.url = init.url || '';
        this.redirected = false;
        this.type = 'basic';
        this.bodyUsed = false;
        this.body = null;
    }
    text() { this.bodyUsed = true; return Promise.resolve(this._t); }
    json() { return this.text().then((t) => JSON.parse(t)); }
    arrayBuffer() { return this.text().then((t) => new TextEncoder().encode(t).buffer); }
    blob() { return this.text().then((t) => new Blob([t], { type: this.headers.get('content-type') || '' })); }
    formData() { return this.text().then((t) => { const f = new FormData(); new URLSearchParams(t).forEach((v, k) => f.append(k, v)); return f; }); }
    clone() { return new Response(this._t, { status: this.status, statusText: this.statusText, headers: new Headers(this.headers), url: this.url }); }
    static json(d, init) { const h = new Headers((init && init.headers) || {}); h.set('content-type', 'application/json'); return new Response(JSON.stringify(d), Object.assign({}, init, { headers: h })); }
    static error() { return new Response('', { status: 0 }); }
}
class Request {
    constructor(input, init) {
        init = init || {};
        const r = input instanceof Request ? input : null;
        this.url = N.resolve(r ? r.url : String(input));
        this.method = String(init.method || (r && r.method) || 'GET').toUpperCase();
        this.headers = new Headers(init.headers || (r && r.headers));
        this.body = init.body !== undefined ? init.body : r ? r.body : null;
        this.signal = init.signal || (r && r.signal) || null;
        this.credentials = init.credentials || 'same-origin';
        this.mode = init.mode || 'cors';
    }
    clone() { return new Request(this); }
}
let abortSeq = 0;
class AbortSignal extends EventTarget {
    constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; this._key = 'a' + (abortSeq++); }
    _lkey() { return this._key; }
    _parentForEvents() { return null; }
    throwIfAborted() { if (this.aborted) throw this.reason; }
    static abort(r) { const s = new AbortSignal(); s.aborted = true; s.reason = r || new DOMException('Abandon', 'AbortError'); return s; }
    static timeout(ms) { const c = new AbortController(); setTimer(() => c.abort(new DOMException('Délai dépassé', 'TimeoutError')), ms, [], false); return c.signal; }
}
class AbortController {
    constructor() { this.signal = new AbortSignal(); }
    abort(r) {
        const s = this.signal;
        if (s.aborted) return;
        s.aborted = true;
        s.reason = r === undefined ? new DOMException('Abandon', 'AbortError') : r;
        fire(s, new Event('abort'), null);
    }
}
function fetch(input, init) {
    const req = new Request(input, init);
    const body = bodyText(req.body, req.headers);
    const signal = req.signal;
    return new Promise((resolve, reject) => {
        if (signal && signal.aborted) { reject(signal.reason); return; }
        setTimer(() => {
            if (signal && signal.aborted) { reject(signal.reason); return; }
            if (req.url.startsWith('blob:')) {
                const b = blobs.get(req.url);
                if (b) resolve(new Response(b._t, { headers: { 'content-type': b.type }, url: req.url })); else reject(new TypeError('Échec de la requête : ' + req.url));
                return;
            }
            if (req.url.startsWith('data:')) {
                const m = /^data:([^,;]*)(;base64)?,(.*)$/s.exec(req.url) || [];
                const t = m[2] ? atob(m[3] || '') : decQ(m[3] || '');
                resolve(new Response(t, { headers: { 'content-type': m[1] || 'text/plain' }, url: req.url }));
                return;
            }
            let r = null;
            try { r = N.http(req.method, req.url, body, req.headers.get('content-type')); } catch (e) { reject(e); return; }
            if (!r) { reject(new TypeError('Échec de la requête : ' + req.url)); return; }
            const h = new Headers();
            if (r.type) h.set('content-type', r.type);
            resolve(new Response(r.text, { status: r.status, statusText: r.status === 200 ? 'OK' : '', headers: h, url: r.url }));
        }, 0, [], false);
    });
}
let xhrSeq = 0;
class XMLHttpRequestEventTarget extends EventTarget {
    constructor() { super(); this._key = 'q' + (xhrSeq++); }
    _lkey() { return this._key; }
    _parentForEvents() { return null; }
}
class XMLHttpRequest extends XMLHttpRequestEventTarget {
    constructor() {
        super();
        this.readyState = 0; this.status = 0; this.statusText = ''; this.responseText = ''; this.response = '';
        this.responseType = ''; this.responseURL = ''; this.responseXML = null; this.timeout = 0; this.withCredentials = false;
        this.upload = new XMLHttpRequestEventTarget();
        this._h = new Headers(); this._rh = new Headers(); this._aborted = false;
        for (const t of ['readystatechange', 'loadstart', 'progress', 'load', 'error', 'abort', 'timeout', 'loadend']) this['on' + t] = null;
    }
    _ev(t) { const e = new ProgressEvent(t, { lengthComputable: false }); fire(this, e, null); }
    open(m, u, async) {
        this._m = String(m).toUpperCase();
        this._u = N.resolve(String(u));
        this._async = async !== false;
        this._aborted = false;
        this._h = new Headers();
        this.readyState = 1;
        this._ev('readystatechange');
    }
    setRequestHeader(k, v) { this._h.append(k, v); }
    getResponseHeader(k) { return this._rh.get(k); }
    getAllResponseHeaders() { let s = ''; this._rh.forEach((v, k) => { s += k + ': ' + v + '\r\n'; }); return s; }
    overrideMimeType() {}
    abort() { if (this.readyState === 0 || this.readyState === 4) return; this._aborted = true; this.readyState = 0; this._ev('abort'); this._ev('loadend'); }
    send(body) {
        const b = bodyText(body, this._h);
        const run = () => {
            if (this._aborted) return;
            this._ev('loadstart');
            let r = null;
            try { r = N.http(this._m, this._u, b, this._h.get('content-type')); } catch (e) { r = null; }
            if (this._aborted) return;
            if (!r) { this.readyState = 4; this.status = 0; this._ev('readystatechange'); this._ev('error'); this._ev('loadend'); return; }
            this.status = r.status;
            this.statusText = r.status === 200 ? 'OK' : '';
            this.responseURL = r.url;
            this._rh = new Headers();
            if (r.type) this._rh.set('content-type', r.type);
            this.readyState = 2; this._ev('readystatechange');
            this.readyState = 3; this._ev('readystatechange');
            this.responseText = r.text;
            const rt = this.responseType;
            if (rt === 'json') { try { this.response = JSON.parse(r.text); } catch (e) { this.response = null; } }
            else if (rt === 'arraybuffer') this.response = new TextEncoder().encode(r.text).buffer;
            else if (rt === 'blob') this.response = new Blob([r.text], { type: r.type });
            else if (rt === 'document') this.response = this.responseXML = new DOMParser().parseFromString(r.text, 'text/html');
            else this.response = r.text;
            this.readyState = 4; this._ev('readystatechange'); this._ev('load'); this._ev('loadend');
        };
        if (this._async) setTimer(run, 0, [], false); else run();
    }
}
XMLHttpRequest.UNSENT = 0; XMLHttpRequest.OPENED = 1; XMLHttpRequest.HEADERS_RECEIVED = 2; XMLHttpRequest.LOADING = 3; XMLHttpRequest.DONE = 4;

/* ---- Range (no layout: no rectangles), getSelection, DOMParser ---- */
class Range {
    constructor() { this.startContainer = this.endContainer = document; this.startOffset = this.endOffset = 0; this.collapsed = true; }
    get commonAncestorContainer() { return this.startContainer; }
    setStart(n, o) { this.startContainer = n; this.startOffset = o; this.collapsed = n === this.endContainer && o === this.endOffset; }
    setEnd(n, o) { this.endContainer = n; this.endOffset = o; this.collapsed = n === this.startContainer && o === this.startOffset; }
    setStartBefore(n) { this.setStart(n.parentNode, 0); }
    setStartAfter(n) { this.setStart(n.parentNode, 0); }
    setEndBefore(n) { this.setEnd(n.parentNode, 0); }
    setEndAfter(n) { this.setEnd(n.parentNode, 0); }
    selectNode(n) { this.setStart(n.parentNode, 0); this.setEnd(n.parentNode, 0); }
    selectNodeContents(n) { this.setStart(n, 0); this.setEnd(n, n.childNodes ? n.childNodes.length : 0); }
    collapse(toStart) { if (toStart) this.setEnd(this.startContainer, this.startOffset); else this.setStart(this.endContainer, this.endOffset); }
    cloneRange() { const r = new Range(); r.setStart(this.startContainer, this.startOffset); r.setEnd(this.endContainer, this.endOffset); return r; }
    detach() {}
    deleteContents() {}
    insertNode(n) { const c = this.startContainer; if (c && c.insertBefore) c.insertBefore(n, c.childNodes[this.startOffset] || null); }
    createContextualFragment(html) {
        const t = document.createElement('template');
        t.innerHTML = String(html);
        const f = document.createDocumentFragment();
        while (t.firstChild) f.appendChild(t.firstChild);
        return f;
    }
    getBoundingClientRect() { return { x: 0, y: 0, top: 0, left: 0, right: 0, bottom: 0, width: 0, height: 0 }; }
    getClientRects() { return list([]); }
    toString() { return ''; }
}
const selection = { rangeCount: 0, isCollapsed: true, type: 'None', anchorNode: null, focusNode: null,
    removeAllRanges() {}, addRange() {}, getRangeAt() { return new Range(); }, collapse() {}, toString() { return ''; } };
class DOMParser {
    parseFromString(str, type) {
        const d = implementation.createHTMLDocument('');
        const s2 = String(str);
        const head = /<head[^>]*>([\s\S]*?)<\/head>/i.exec(s2), body = /<body[^>]*>([\s\S]*)<\/body>/i.exec(s2);
        if (head) d.head.innerHTML = head[1];
        d.body.innerHTML = body ? body[1] : head ? s2.replace(head[0], '') : s2;
        return d;
    }
}
class XMLSerializer { serializeToString(n) { return n.outerHTML !== undefined ? n.outerHTML : n.nodeType === 9 ? n.documentElement.outerHTML : String(n.nodeValue || ''); } }

/* ---- messages between scripts (MessageChannel, postMessage) ---- */
let portSeq = 0;
class MessagePort extends EventTarget {
    constructor() { super(); this._other = null; this._key = 'p' + (portSeq++); this.onmessage = null; }
    postMessage(data) {
        const o = this._other;
        if (!o) return;
        setTimer(() => { const ev = new Event('message'); ev.data = data; ev.ports = []; ev.origin = ''; fire(o, ev, null); },
                 0, [], false);
    }
    start() {}
    close() { if (this._other) this._other._other = null; this._other = null; }
    _lkey() { return this._key; }
}
class MessageChannel {
    constructor() { this.port1 = new MessagePort(); this.port2 = new MessagePort(); this.port1._other = this.port2; this.port2._other = this.port1; }
}
class MessageEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.data = init.data; this.origin = init.origin || ''; this.source = init.source || null; this.ports = init.ports || []; }
}
/* the observers: nothing to report yet (no layout, no change records) */
class MutationObserver { constructor(cb) { this._cb = cb; } observe() {} disconnect() {} takeRecords() { return []; } }
class IntersectionObserver { constructor(cb) { this._cb = cb; } observe() {} unobserve() {} disconnect() {} takeRecords() { return []; } }
class ResizeObserver { constructor(cb) { this._cb = cb; } observe() {} unobserve() {} disconnect() {} }
const t0 = Date.now();
const performance = {
    timeOrigin: t0,
    now: () => Date.now() - t0,
    timing: { navigationStart: t0, responseStart: t0, domContentLoadedEventStart: t0, loadEventStart: t0 },
    navigation: { type: 0, redirectCount: 0 },
    mark() {}, measure() {}, clearMarks() {}, clearMeasures() {},
    getEntries: () => [], getEntriesByName: () => [], getEntriesByType: () => [],
};

/* ---- window ---- */
const window = globalThis;
class HTMLDocument extends Document {}
class XMLDocument extends Document {}
const document = new HTMLDocument();
const location = {
    get href() { return N.url(); },
    set href(v) { N.navigate(N.resolve(String(v))); },
    assign(v) { N.navigate(N.resolve(String(v))); },
    replace(v) { N.navigate(N.resolve(String(v))); },
    reload() { N.navigate(N.url()); },
    get protocol() { return parts().protocol; },
    get host() { return parts().host; },
    get hostname() { return parts().host.split(':')[0]; },
    get port() { return parts().host.split(':')[1] || ''; },
    get pathname() { return parts().path; },
    get search() { return parts().search; },
    get hash() { return parts().hash; },
    set hash(v) {},
    get origin() { const p = parts(); return p.protocol + '//' + p.host; },
    toString() { return N.url(); },
};
function parts() {
    const u = N.url();
    const m = /^([a-z]+:)(\/\/([^/?#]*))?([^?#]*)(\?[^#]*)?(#.*)?$/i.exec(u) || [];
    return { protocol: m[1] || '', host: m[3] || '', path: m[4] || '/', search: m[5] || '', hash: m[6] || '' };
}
const storage = () => {
    const m = new Map();
    return {
        getItem: (k) => m.has(String(k)) ? m.get(String(k)) : null,
        setItem: (k, v) => { m.set(String(k), String(v)); },
        removeItem: (k) => { m.delete(String(k)); },
        clear: () => m.clear(),
        key: (i) => [...m.keys()][i] || null,
        get length() { return m.size; },
    };
};
/* a value as the developer tools show it (console.log, the console's line) */
function showVal(v, depth, seen) {
    depth = depth || 0;
    seen = seen || [];
    const t = typeof v;
    if (v === null) return 'null';
    if (t === 'undefined') return 'undefined';
    if (t === 'string') return depth ? JSON.stringify(v.length > 200 ? v.slice(0, 200) + '\u2026' : v) : v;
    if (t === 'number' || t === 'boolean' || t === 'bigint') return String(v);
    if (t === 'symbol') return v.toString();
    if (t === 'function') return (/^class[\s{]/.test(Function.prototype.toString.call(v)) ? 'class ' : 'function ') + (v.name || '') + '()';
    if (v instanceof Error) return (v.name || 'Error') + ': ' + v.message + (depth || !v.stack ? '' : '\n' + v.stack);
    if (typeof Node === 'function' && v instanceof Node) {
        if (v.nodeType === 1) {
            let s = '<' + v.tagName.toLowerCase();
            if (v.id) s += ' id="' + v.id + '"';
            const c = v.getAttribute('class');
            if (c) s += ' class="' + c + '"';
            return s + '>';
        }
        if (v.nodeType === 3) return '#text ' + JSON.stringify(String(v.data).slice(0, 80));
        if (v.nodeType === 9) return '#document';
        return v.nodeName || '#node';
    }
    if (v === window) return 'Window';
    if (seen.includes(v)) return '[circulaire]';
    if (depth > 2) return Array.isArray(v) ? 'Array(' + v.length + ')' : '{\u2026}';
    seen.push(v);
    try {
        if (Array.isArray(v)) {
            const items = v.slice(0, 50).map((x) => showVal(x, depth + 1, seen));
            if (v.length > 50) items.push('\u2026 ' + (v.length - 50) + ' de plus');
            return '[' + items.join(', ') + ']';
        }
        if (v instanceof Map) return 'Map(' + v.size + ') {' + [...v].slice(0, 30).map(([k, x]) => showVal(k, depth + 1, seen) + ' => ' + showVal(x, depth + 1, seen)).join(', ') + '}';
        if (v instanceof Set) return 'Set(' + v.size + ') {' + [...v].slice(0, 30).map((x) => showVal(x, depth + 1, seen)).join(', ') + '}';
        if (v instanceof Promise) return 'Promise';
        if (v instanceof Date) return v.toISOString();
        if (v instanceof RegExp) return String(v);
        const keys = Object.keys(v);
        const name = v.constructor && v.constructor !== Object && v.constructor.name ? v.constructor.name + ' ' : '';
        const parts = keys.slice(0, 40).map((k) => {
            let x;
            try { x = v[k]; } catch (e) { x = '(erreur)'; }
            return (/^[A-Za-z_$][\w$]*$/.test(k) ? k : JSON.stringify(k)) + ': ' + showVal(x, depth + 1, seen);
        });
        if (keys.length > 40) parts.push('\u2026 ' + (keys.length - 40) + ' de plus');
        return name + '{' + parts.join(', ') + '}';
    } finally { seen.pop(); }
}
const consoleOut = (lvl) => (...a) => {
    let s;
    try { s = a.map((x) => showVal(x)).join(' '); } catch (e) { s = a.map(String).join(' '); }
    N.log(lvl, s);
};
const consoleTimes = new Map();

Object.assign(window, {
    window, self: window, top: window, parent: window, frames: window, document, location,
    navigator: { userAgent: N.ua(), language: 'fr-FR', languages: ['fr-FR', 'fr'], platform: 'FarfaOS',
                 cookieEnabled: true, onLine: true, vendor: 'FarfaOS', appName: 'Netscape',
                 hardwareConcurrency: 2, maxTouchPoints: 0 },
    history: { length: 1, state: null, pushState() {}, replaceState() {}, back() { N.navigate('about:back'); }, forward() {}, go() {} },
    screen: { width: 1920, height: 1080, availWidth: 1920, availHeight: 1040, colorDepth: 32 },
    innerWidth: 1080, innerHeight: 700, outerWidth: 1100, outerHeight: 760, devicePixelRatio: 1,
    scrollX: 0, scrollY: 0, pageXOffset: 0, pageYOffset: 0,
    console: { log: consoleOut(0), info: consoleOut(0), debug: consoleOut(0), warn: consoleOut(1), error: consoleOut(2),
               trace(...m) { consoleOut(0)(...m, '\n' + (new Error().stack || '')); },
               dir: consoleOut(0), dirxml: consoleOut(0), table: consoleOut(0), count() {}, countReset() {},
               group: consoleOut(0), groupCollapsed: consoleOut(0), groupEnd() {}, clear() {},
               time(l) { consoleTimes.set(String(l === undefined ? 'default' : l), Date.now()); },
               timeLog(l) { const k = String(l === undefined ? 'default' : l); if (consoleTimes.has(k)) consoleOut(0)(k + ' : ' + (Date.now() - consoleTimes.get(k)) + ' ms'); },
               timeEnd(l) { const k = String(l === undefined ? 'default' : l); if (consoleTimes.has(k)) { consoleOut(0)(k + ' : ' + (Date.now() - consoleTimes.get(k)) + ' ms'); consoleTimes.delete(k); } },
               assert(c, ...m) { if (!c) consoleOut(2)('Assertion :', ...m); } },
    alert: (m) => N.alert(m === undefined ? '' : String(m)),
    confirm: (m) => { N.alert(String(m)); return true; },
    prompt: () => null,
    open: (u) => { if (u) N.open(N.resolve(String(u))); return null; },
    close() {}, focus() {}, blur() {}, print() {}, stop() {},
    scrollTo() {}, scrollBy() {}, scroll() {},
    getComputedStyle: (el) => el && el.style ? el.style : makeStyle(document.createElement('div')),
    matchMedia: (q) => ({ matches: /max-width|prefers-color-scheme:\s*light/.test(q) ? false : false, media: q,
                         addListener() {}, removeListener() {}, addEventListener() {}, removeEventListener() {} }),
    localStorage: storage(), sessionStorage: storage(),
    postMessage(data, origin) {
        setTimer(() => fire(window, new MessageEvent('message', { data, origin: location.origin, source: window }), null),
                 0, [], false);
    },
    URL, URLSearchParams, TextEncoder, TextDecoder, atob, btoa, DOMException, Blob, File, FormData, crypto,
    Headers, Request, Response, AbortController, AbortSignal, fetch, XMLHttpRequest, XMLHttpRequestEventTarget,
    getSelection: () => selection, Range, DOMParser, XMLSerializer, ProcessingInstruction, CDATASection,
    DocumentType, Attr, HTMLDocument, XMLDocument, HTMLSlotElement,
    customElements, performance, UIEvent, FocusEvent, PointerEvent, WheelEvent, PopStateEvent, HashChangeEvent,
    ErrorEvent, PromiseRejectionEvent, ProgressEvent, AnimationEvent, TransitionEvent, NodeFilter, TreeWalker, NodeIterator, NodeList, HTMLCollection, MessageChannel, MessagePort, MessageEvent, MutationObserver, IntersectionObserver,
    ResizeObserver, CharacterData, ShadowRoot, HTMLTemplateElement, HTMLMediaElement, HTMLVideoElement,
    HTMLAudioElement, HTMLScriptElement, HTMLStyleElement, HTMLLinkElement, HTMLDivElement, HTMLSpanElement,
    HTMLIFrameElement, HTMLUnknownElement, SVGElement,
    Node, Element, HTMLElement, Text, Comment, Document, DocumentFragment, Event, CustomEvent, MouseEvent,
    KeyboardEvent, EventTarget, HTMLAnchorElement, HTMLImageElement, HTMLInputElement, HTMLTextAreaElement,
    HTMLSelectElement, HTMLOptionElement, HTMLButtonElement, HTMLFormElement, HTMLCanvasElement, DOMTokenList,
    Image: function () { return document.createElement('img'); },
});
/* Window: the class of window (a page may patch Window.prototype) */
class Window extends EventTarget {}
window.Window = Window;
try { Object.setPrototypeOf(window, Window.prototype); } catch (e) { /* kept as is */ }

/* window's own: they work called alone too (const d = dispatchEvent; d(ev)) */
for (const k of ['addEventListener', 'removeEventListener', 'dispatchEvent']) {
    const f = EventTarget.prototype[k];
    window[k] = function (...a) { return f.apply(this === undefined || this === null ? window : this, a); };
}
window._lkey = EventTarget.prototype._lkey;
window._parentForEvents = () => null;
Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8; Node.DOCUMENT_NODE = 9;
Node.DOCUMENT_FRAGMENT_NODE = 11;

/* ---- what the host calls ---- */
Object.defineProperty(globalThis, '__fjs', { value: {
    /* a user action on node id: true if a script prevented the default action */
    event(type, id) {
        const t = wrap(id);
        if (!t) return false;
        const ev = type === 'click' ? new MouseEvent('click', { bubbles: true, cancelable: true })
                                    : new Event(type, { bubbles: true, cancelable: type === 'submit' });
        ev.isTrusted = true;
        t.dispatchEvent(ev);
        return ev.defaultPrevented;
    },
    timer(id) {
        const t = timers.get(id);
        if (!t) return;
        if (!t.repeat) timers.delete(id); else N.setTimer(id, t.ms);
        try { t.fn.apply(window, t.args || []); } catch (e) { reportError(e); }
    },
    ready(stage) {
        if (stage === 1) {
            document.dispatchEvent(new Event('DOMContentLoaded', { bubbles: true }));
        } else {
            const ev = new Event('load');
            fire(window, ev, null);
            const b = document.body;
            if (b) { const code = b.getAttribute('onload'); if (code) { try { new Function('event', code).call(window, ev); } catch (e) { reportError(e); } } }
        }
    },
    report: reportError,
    /* a <script src> ran (ok) or could not be fetched */
    scriptEvent(id, ok) {
        const t = wrap(id);
        if (t) t.dispatchEvent(new Event(ok ? 'load' : 'error'));
    },
    /* the console's line (F12): the result as text */
    show(v) { try { return showVal(v); } catch (e) { return String(v); } },
}});
})();

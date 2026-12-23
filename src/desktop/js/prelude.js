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
    o = t === 1 ? new (elementClass(N.tag(id)))(id) : t === 3 ? new Text(id) : t === 11 ? new DocumentFragment(id)
        : new Comment(id);
    nodes[id] = o;
    return o;
}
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
}
class CustomEvent extends Event {
    constructor(type, init) { super(type, init); this.detail = init && init.detail !== undefined ? init.detail : null; }
}
class MouseEvent extends Event {
    constructor(type, init) { super(type, init); init = init || {}; this.button = init.button || 0;
        this.clientX = init.clientX || 0; this.clientY = init.clientY || 0; }
}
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
    _lkey() { return typeof this.__id === 'number' ? this.__id : this === window ? 'w' : 'd'; }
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
class Node extends EventTarget {
    constructor(id) { super(); Object.defineProperty(this, '__id', { value: id }); }
    get nodeType() { return N.type(this.__id); }
    get nodeName() { const t = this.nodeType; return t === 1 ? this.tagName : t === 3 ? '#text' : t === 11 ? '#document-fragment' : '#comment'; }
    get parentNode() { const p = N.parent(this.__id); return p === N.root().html ? document.documentElement : wrap(p); }
    get parentElement() { const p = this.parentNode; return p && p.nodeType === 1 ? p : null; }
    get firstChild() { return wrap(N.first(this.__id)); }
    get lastChild() { return wrap(N.last(this.__id)); }
    get nextSibling() { return wrap(N.next(this.__id)); }
    get previousSibling() { return wrap(N.prev(this.__id)); }
    get childNodes() { const a = []; for (let c = N.first(this.__id); c >= 0; c = N.next(c)) a.push(wrap(c)); return a; }
    get ownerDocument() { return document; }
    get isConnected() { const r = N.root().html; for (let p = this.__id; p >= 0; p = N.parent(p)) if (p === r) return true; return false; }
    hasChildNodes() { return N.first(this.__id) >= 0; }
    get textContent() { return N.text(this.__id); }
    set textContent(v) { N.setText(this.__id, v === null || v === undefined ? '' : String(v)); }
    get nodeValue() { return this.nodeType === 1 ? null : N.text(this.__id); }
    set nodeValue(v) { if (this.nodeType !== 1) N.setText(this.__id, String(v)); }
    appendChild(c) { if (idOf(c) < 0) throw new TypeError('appendChild : pas un nœud'); N.insert(this.__id, c.__id, -1); return c; }
    insertBefore(c, ref) { N.insert(this.__id, idOf(c), ref ? idOf(ref) : -1); return c; }
    removeChild(c) { if (N.parent(idOf(c)) !== this.__id) throw new Error('removeChild : pas un enfant'); N.remove(c.__id); return c; }
    replaceChild(nc, oc) { this.insertBefore(nc, oc); this.removeChild(oc); return oc; }
    remove() { N.remove(this.__id); }
    append(...a) { for (const x of a) this.appendChild(typeof x === 'string' ? document.createTextNode(x) : x); }
    prepend(...a) { const f = this.firstChild; for (const x of a) this.insertBefore(typeof x === 'string' ? document.createTextNode(x) : x, f); }
    before(...a) { const p = this.parentNode; if (p) for (const x of a) p.insertBefore(typeof x === 'string' ? document.createTextNode(x) : x, this); }
    after(...a) { const p = this.parentNode, n = this.nextSibling; if (p) for (const x of a) p.insertBefore(typeof x === 'string' ? document.createTextNode(x) : x, n); }
    replaceWith(...a) { this.before(...a); this.remove(); }
    contains(o) { for (let p = idOf(o); p >= 0; p = N.parent(p)) if (p === this.__id) return true; return false; }
    cloneNode(deep) {
        const t = this.nodeType;
        if (t === 3) return document.createTextNode(this.nodeValue);
        if (t !== 1) return document.createComment('');
        const e = document.createElement(this.localName);
        for (const n of N.attrNames(this.__id)) e.setAttribute(n, N.getAttr(this.__id, n));
        if (deep) e.innerHTML = this.innerHTML;
        return e;
    }
    _parentForEvents() { const p = N.parent(this.__id); return p === N.root().html ? document.documentElement : p < 0 ? (this.__id === N.root().html ? document : null) : wrap(p); }
}
class Text extends Node {
    get data() { return this.nodeValue; }
    set data(v) { this.nodeValue = v; }
    get length() { return this.nodeValue.length; }
    get wholeText() { return this.nodeValue; }
}
class Comment extends Node {}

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

function queryAll(root, sel) {
    const r = N.query(root, String(sel), true);
    if (r === null) throw new SyntaxError("Sélecteur non pris en charge : " + sel);
    return r.map(wrap);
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
    setAttribute(n, v) { N.setAttr(this.__id, String(n).toLowerCase(), String(v)); }
    removeAttribute(n) { N.removeAttr(this.__id, String(n).toLowerCase()); }
    hasAttribute(n) { return N.getAttr(this.__id, String(n).toLowerCase()) !== null; }
    toggleAttribute(n, f) { const h = this.hasAttribute(n); const w = f === undefined ? !h : !!f; if (w) this.setAttribute(n, ''); else this.removeAttribute(n); return w; }
    getAttributeNames() { return N.attrNames(this.__id); }
    get attributes() { return N.attrNames(this.__id).map((n) => ({ name: n, value: N.getAttr(this.__id, n) })); }
    get innerHTML() { return N.html(this.__id, false); }
    set innerHTML(v) { N.setHtml(this.__id, v === null || v === undefined ? '' : String(v)); }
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
    get children() { return this.childNodes.filter((n) => n.nodeType === 1); }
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
for (const ev of ['click', 'input', 'change', 'submit', 'keydown', 'keyup', 'keypress', 'load', 'mousedown', 'mouseup']) {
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
    get elements() { return this.querySelectorAll('input, select, textarea, button'); }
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
class HTMLCanvasElement extends HTMLElement { getContext() { return null; } }
class DocumentFragment extends Node {
    querySelector(s) { return queryAll(this.__id, s)[0] || null; }
    querySelectorAll(s) { return queryAll(this.__id, s); }
    get children() { return this.childNodes.filter((n) => n.nodeType === 1); }
    getElementById(i) { return this.querySelector('#' + i); }
}
const TAGS = { a: HTMLAnchorElement, img: HTMLImageElement, input: HTMLInputElement, textarea: HTMLTextAreaElement,
               select: HTMLSelectElement, option: HTMLOptionElement, button: HTMLButtonElement, form: HTMLFormElement,
               canvas: HTMLCanvasElement };
function elementClass(tag) { return TAGS[tag] || HTMLElement; }

/* ---- document ---- */
class Document extends EventTarget {
    get documentElement() { return wrap(N.root().html); }
    get head() { return wrap(N.root().head); }
    get body() { return wrap(N.root().body); }
    get nodeType() { return 9; }
    get readyState() { return N.ready(); }
    get title() { const t = this.querySelector('title'); return t ? t.textContent.trim() : ''; }
    set title(v) { let t = this.querySelector('title'); if (!t) { t = this.createElement('title'); this.head.appendChild(t); } t.textContent = v; }
    get URL() { return N.url(); }
    get documentURI() { return N.url(); }
    get location() { return location; }
    set location(v) { location.href = v; }
    get referrer() { return ''; }
    get cookie() { return cookieJar; }
    set cookie(v) { const p = String(v).split(';')[0]; cookieJar = cookieJar ? cookieJar + '; ' + p : p; }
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
    createComment(s) { return wrap(N.createText('')); }
    createDocumentFragment() { return wrap(N.createFragment()); }
    createEvent(t) { const e = new Event(''); e.initEvent = function (type, b, c) { this.type = type; this.bubbles = !!b; this.cancelable = !!c; }; return e; }
    getElementById(i) { return wrap(N.byId(String(i))); }
    querySelector(s) { return queryAll(N.root().html, s)[0] || (N.matches(N.root().html, s) ? this.documentElement : null); }
    querySelectorAll(s) { return queryAll(N.root().html, s); }
    getElementsByTagName(t) { return queryAll(N.root().html, t); }
    getElementsByClassName(c) { return this.documentElement.getElementsByClassName(c); }
    getElementsByName(n) { return queryAll(N.root().html, '[name="' + n + '"]'); }
    write(...s) { N.write(s.join('')); }
    writeln(...s) { N.write(s.join('') + '\n'); }
    open() { return this; }
    close() {}
    hasFocus() { return true; }
    _parentForEvents() { return window; }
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

/* ---- window ---- */
const window = globalThis;
const document = new Document();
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
const consoleOut = (lvl) => (...a) => N.log(lvl, a.map((x) => {
    if (typeof x === 'string') return x;
    try { return JSON.stringify(x); } catch (e) { return String(x); }
}).join(' '));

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
               trace: consoleOut(0), dir: consoleOut(0), table: consoleOut(0), group() {}, groupEnd() {},
               time() {}, timeEnd() {}, assert(c, ...m) { if (!c) consoleOut(2)('Assertion :', ...m); } },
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
    Node, Element, HTMLElement, Text, Comment, Document, DocumentFragment, Event, CustomEvent, MouseEvent,
    KeyboardEvent, EventTarget, HTMLAnchorElement, HTMLImageElement, HTMLInputElement, HTMLTextAreaElement,
    HTMLSelectElement, HTMLOptionElement, HTMLButtonElement, HTMLFormElement, HTMLCanvasElement, DOMTokenList,
    Image: function () { return document.createElement('img'); },
});
for (const k of ['addEventListener', 'removeEventListener', 'dispatchEvent', '_lkey']) window[k] = EventTarget.prototype[k];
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
}});
})();

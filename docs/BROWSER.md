# Kyouko's browser (`browser`)

The first TouhouOS web browser: a Kappa window around the Hatate engine (`user/lib/web`), libhttp and libtls for the network, libttf for
text (Gensokyo Sans) and libimg for pictures. Phase 1 (pages without JavaScript) was written on the branch `agent/browser`; **phase 2 runs
the pages' scripts with Kosuzu** (`user/lib/js`), branch `agent/browser-js` (2026-12-01): see "Scripts" below. **WebSocket** (RFC 6455
in libhttp, the WHATWG API in the browser) came on branch `agent/browser-ws` (2026-12-15): see "WebSocket".

**Why Kyouko.** Kyouko Kasodani is the yamabiko, the mountain echo: she shouts into the valley and an answer comes back, which is what a
browser does with a URL. The pieces around her keep their names: Hatate (the engine) looks at the page through her camera, Kosuzu (the
JavaScript engine) will read its scripts, and Yukari (the network, docs/THEMING.md) opens the gaps the packets travel through. The
start menu says "Kyouko's Browser" (the desktop icon says "Browser", with the torii: the gate between worlds), the window is titled with
the page's title, and the error pages are hers: a plain sentence from the library that found the fault, next to the joke ("Nothing here
but the wind", "That voice is not who it claims to be", "The echo never came back"). The older plan's name, "Bunbunmaru Browser", was
dropped because "Bunbunmaru News" is already an application.

## What it does

`browser [--trace] [URL | PATH]`, or the start menu. A window with a menu bar, a toolbar (back, forward, reload or stop, home, a lock for
verified https pages or a warning triangle for plain http, the address field, Go), a find bar (Ctrl+F), the page, a scroll bar and a
status line (the link under the pointer, progress, notes). Keys and limits are listed on `about:browser` and in `man browser`.

Two fonts are at work and they are separate: the window's chrome (menus, toolbar, find bar, status line, tooltips) is the toolkit's, which since the merge of
`agent/desktop-fonts` is Gensokyo Sans at 13 px, proportional and kerned (docs/TTF.md, "The desktop in Gensokyo Sans"), so the window code **measures**
(`kc_text_width`) where it places things and never counts 8 px cells; the page's text is `fonts.c`'s, through libttf directly at the CSS size. They read the same
file, `/ScarletDevilMansion/share/fonts/GensokyoSans-Regular.ttf`.

| Area | Done |
|------|------|
| Addresses | `http://`, `https://`, `file://` and plain paths (`/x`, `./x`, `~/x`; a folder is shown as an index), `data:`, `about:home`, `about:browser`, `about:blank`; text typed without a scheme becomes `https://` (names with a dot) or `http://` (localhost, addresses, plain names) |
| Network | libhttp on worker threads (4 at once, main page first): redirects (10), chunked and gzip/deflate bodies, the response's charset; the page is parsed while it arrives; `https` through libtls with the certificate checked against `$SSL_CERT_FILE` or `/Hakurei/etc/ssl/cacert.pem`: a refusal is an error page with the library's sentence and **no "continue anyway"**; a page's WebSockets (`ws:`, `wss:`) on threads of their own |
| Painting | the whole display list: rectangles and rounded corners, borders (solid, dotted, dashed, double, groove, ridge, inset, outset, joined along the diagonal, rounded), text in Gensokyo Sans with kerning and sub-pixel positions, pictures (copied, enlarged bilinearly, shrunk with an area average), clips, opacity, scroll boxes with scroll bars, shadows, ellipses, and the form controls drawn from their item data; at hi-dpi the page is drawn at the screen's resolution (no enlarging) |
| Interaction | hover and cursor shapes, links, text selection by drag, double click (word) and triple click (paragraph), copy to the Fairies clipboard (1000 bytes: the protocol's limit), find in page, scrolling by wheel, arrows, PageUp/Down, Home/End, Space, scroll bar; scroll boxes scroll under the wheel |
| Forms | text fields and text areas (typing, caret, selection with the keyboard, Ctrl+A/C/X/V, maxlength, password bullets), check boxes, radio buttons, selects (a list drawn over the page), buttons, Tab and Shift+Tab, Enter submits; `method=get` forms navigate to the query URL |
| History | back, forward, reload, stop; the scroll position comes back; fragment links scroll without a fetch; the old page stays on screen until the new one has something to show |
| Pages of its own | the start page, the keys and limits, an empty page, error pages (DNS, refused, timeout, certificate, no root store, cut or garbled answers, redirect loops, too big, missing file, permission, wrong scheme, not an address, an unsupported kind of file, HTTP statuses), the index of a folder |
| Limits (all say so on screen) | a page 8 MiB, a stylesheet or picture 6 MiB, 400 requests per page, 20 s of silence, 90 s per download, 160 MiB of memory for a document, 10 redirects; `file:` is only fetched for pages that are themselves files |

## How the pieces connect

```
 main.c  (Kappa window: menus, toolbar, find bar, scroll bar, status)  ──  core.h API  ──  host callbacks (redraw, clipboard)
   │
 core.c   navigation, history, page lifecycle, rendering          input.c   pointer, wheel, keys, selection, find
 forms.c  text editing, select list, Tab, link/submit actions      errpage.c error pages, about:home, about:browser, about:blank
   │                              │
 loader.c  worker threads         paint.c  display list -> pixels      fonts.c  WebFontProvider on libttf (+ bitmap fallback)
   │  libhttp / libtls / libz            │  libimg
 urls.c  what a person types, file: URLs, origins and sites
   │
 script.c, domapi.c, dom_prelude.h  a page's Kosuzu runtime and the DOM binding
 net.c     fetch and XMLHttpRequest over the loader, the CORS rules      storage.c  localStorage and sessionStorage
 modules.c <script type=module>: the graph fetched, then linked through Kosuzu's load_module hook; import maps
 websocket.c  a page's WebSockets: the checks, the events      wsconn.c  the connections, a thread each, over libhttp's httpws.h
```

Nothing in the core includes the toolkit: `tests/host/browsertool.c` runs whole sessions (open, click, type, find, copy, screenshot) on the
host, and the QEMU tests only have to prove the window code and the real machine.

| File | What |
|------|------|
| `user/bin/browser/main.c` | the window: layout, toolbar, find bar, menus, key and pointer translation, the paint trace |
| `user/bin/browser/core.{h,c}` | `BrCore`: the current page and the incoming one, history, loading by content type, subresources for the engine, rendering, the status line |
| `user/bin/browser/input.c` | pointer, wheel, keys, selection (drag, word, paragraph), copy, find |
| `user/bin/browser/forms.c` | field editing (caret, selection, scroll), the select list, Tab order, what a click on a link or button does |
| `user/bin/browser/loader.{h,c}` | `BrLoader`: fetches on threads (http, https, file, data; any method, a body, headers), limits, events, the folder index, the shared root store and resolver lock, the cookie jar and its lock |
| `user/bin/browser/fonts.{h,c}` | `WebFontProvider` on libttf and the text drawing (kerning, made-up bold and italic, bitmap fallback, hi-dpi) |
| `user/bin/browser/paint.{h,c}` | the rasteriser, and the geometry of form controls |
| `user/bin/browser/urls.{h,c}` | typed addresses, `file:` URLs, display forms, a URL's origin, whether two URLs are the same site |
| `user/bin/browser/errpage.c` | the pages the browser makes itself |
| `user/bin/browser/script.{h,c}`, `scriptint.h` | `BrScript`: a page's Kosuzu runtime, the `WebScriptHost`, the budget, timers, the events the browser hands the page, scripts that scripts insert |
| `user/bin/browser/domapi.c` | the natives of the DOM binding (wrappers, the tree, attributes, selectors, styles, layout, form state, the window's services) |
| `user/bin/browser/dom_prelude.h` | the JavaScript half of the binding: the interfaces, events and their dispatch, `window`, `fetch`, `XMLHttpRequest`, `Storage` |
| `user/bin/browser/net.c` | the requests of a page's scripts: the request modes, the same-origin rule, CORS (preflights, the check of the answer, the exposed headers), handing answers back |
| `user/bin/browser/storage.c` | the localStorage and sessionStorage areas: items, the quota, the files in `~/.config/kyouko/storage` |
| `user/bin/browser/modules.c` | script modules: the module sources, the scan for imports, the import map, the jobs in order, the hooks Kosuzu calls |
| `user/bin/browser/websocket.c` | a page's WebSockets: the checks made in C (URL, mixed content, subprotocols, close code and reason), the events handed to the prelude |
| `user/bin/browser/wsconn.{h,c}` | `BrWsHub`: the WebSocket connections, a thread each, their command queues, the events in order, the page's budget, bufferedAmount |
| `user/lib/http/include/httpws.h`, `user/lib/http/src/ws.c` | libhttp's WebSocket client (RFC 6455): see "WebSocket" |
| `initrd/.../patchouli/1/browser.pw` | the manual page |
| `tests/host/browsertool.c`, `tests/host/test_browser.py`, `tests/host/test_browser_js.py`, `tests/host/test_browser_net.py`, `tests/host/test_browser_nav.py`, `tests/host/test_browser_modules.py`, `tests/browser/` | host tests and their fixtures (`js-*.html`: the script test pages) |
| `tests/case_browser.py` | QEMU tests |

### The three engine interfaces (docs/WEB.md)

- **WebFontProvider** (`fonts.c`): `match` picks a face for the font-family list (generic and common names map to Gensokyo Sans; monospace names
  to Gensokyo Mono when `GensokyoMono-*.ttf` exists, else to the 8x16 bitmap font at a whole multiple of its cell, which is what a terminal
  looks like), bold and italic come from `GensokyoSans-Bold/Italic/BoldItalic.ttf` when those files exist and are made up otherwise (a
  glyph drawn twice 0.035 em apart with every advance 0.03 em wider; the outline sheared by 0.2). `measure` is libttf's own text width at the
  CSS size (kerning and ligatures on, advances not rounded: linear in the size, so it equals what is drawn at the device size). A character
  the face has no glyph for is drawn from the toolkit's bitmap font scaled to the text size, and an East Asian wide character takes a whole em;
  the engine and the painter split every run the same way. Files are read from `/ScarletDevilMansion/share/fonts` (`$BROWSER_FONT_DIR` for
  tests). With no font file at all everything is the bitmap font.
- **WebLoader** (`loader.c`, `core.c`): the engine's `fetch` starts a thread-backed download and returns its id; the answer is handed to
  `web_doc_resource_done` on the main thread, never from a worker (the engine wants one thread). Navigation cancels a page's fetches by
  generation. Workers share only the fetch records and chunk queues behind one mutex; the resolver cache in libc has no lock, so the one
  step that touches it (the name lookup, up to libhttp's "connecting to" event) is serialised by the loader; the root store is loaded once
  under a lock by whichever worker needs it first.
- **WebImageDecoder**: `web_image_libimg()`. A picture opened as a page is wrapped in a tiny document and answered from the bytes already in
  hand (no second fetch). The painter keeps area-averaged copies of shrunk pictures in a small cache (24 MiB).

## Scripts

Every HTML page the browser loads from the network or a file (not its own pages, not text or pictures) gets a **Kosuzu runtime and realm of
its own** whose global object is the page's `window`; it lives exactly as long as the page's document. `browser --no-js` (or
`$BROWSER_NOSCRIPT`) opens pages without scripts, and then `<noscript>` content shows as before. Written from the WHATWG HTML and DOM standards
(no other engine's code); the binding is about 2800 lines: `script.c` (the host), `domapi.c` (the natives), `dom_prelude.h` (the JavaScript half).

| Area | What runs |
|------|-----------|
| Scripts | classic scripts, inline and external, in document order; parser-blocking `src`, `defer` (after the parse, in order, before `DOMContentLoaded`), `async` (when they arrive); `document.write` while parsing; `document.currentScript`; `javascript:` links and addresses; scripts that scripts make with `createElement("script")` and insert (inline text at once; `src` fetched and run when it arrives, then `load` or `error` on the element: what script loaders do); modules (`type=module`, see "Modules"); `nomodule` scripts do not run; scripts inside `innerHTML` do not run (as the standard says) |
| Document | `getElementById`, `querySelector(All)`, `getElementsBy{TagName,ClassName,Name}`, `createElement(NS)`, `createTextNode`, `createComment`, `createDocumentFragment`, `createEvent`, `body`, `head`, `documentElement`, `title` (read and write), `URL`, `readyState`, `activeElement`, `forms`, `images`, `links`, `elementFromPoint`, `cookie` (the cookie jar without the HttpOnly cookies, see "Network and storage") |
| Nodes | `textContent`, `nodeValue`, `parentNode`, `childNodes`, `children`, first/last/next/previous (element) siblings, `appendChild`, `insertBefore`, `removeChild`, `replaceChild`, `cloneNode`, `contains`, `append`/`prepend`/`before`/`after`/`remove`/`replaceWith`/`replaceChildren`, `normalize`, `compareDocumentPosition`; `new Text()`, `new DocumentFragment()` |
| Elements | `innerHTML`/`outerHTML` (parsed by Hatate's fragment parser), `insertAdjacentHTML/Element/Text`, attributes (`get/set/remove/has/toggleAttribute`, `attributes`, `dataset`), `id`, `className`, `classList` (a DOMTokenList), `style` (a CSSStyleDeclaration over the style attribute: `el.style.backgroundColor = ...`, `cssText`, `setProperty`), `getComputedStyle`, `getBoundingClientRect`, `offset*`, `client*`, `scroll*`, `scrollIntoView`, `matches`, `closest`, `click()`, `focus()`, `blur()`, `hidden`, `title`, `tabIndex`, `innerText` (as `textContent`), template `content` |
| Forms | `value` of inputs, text areas and selects (read and written; the field on screen follows), `checked`, `selectedIndex`, `options`, `new Option()`, `select.add/remove`, `defaultValue`, `defaultChecked`, `form.elements` (also by name), `form.submit()`, `requestSubmit()`, `reset()`, constraint validation (`required`, `pattern`, min/max length, e-mail and URL types, number ranges, `setCustomValidity`, `checkValidity`) |
| Events | `addEventListener`/`removeEventListener` (capture, `once`, `passive`), `dispatchEvent`, capture, target and bubble phases through the document to the window, `stopPropagation`, `stopImmediatePropagation`, `preventDefault`, `on...` properties and `on...="..."` attributes (compiled with the element, its form and the document in scope; `return false` cancels), `Event`, `CustomEvent`, `MouseEvent`, `KeyboardEvent`, `InputEvent`, `FocusEvent`, `SubmitEvent` |
| Events the browser fires | `mousedown`, `mouseup`, `click` (a link, a submission or a check box only acts when no handler prevented it; a check box changes before its click event and back when it is cancelled), `dblclick`, `keydown` (the default action, typing or scrolling, only when not prevented), `keyup`, `input` (typing, check boxes, selects), `change` (a field that changed when it loses the focus, check boxes, selects), `focus`, `blur`, `submit` (cancelled: no navigation), `DOMContentLoaded` (document), `load` (window; `<body onload>`), `readystatechange` |
| Window | `setTimeout`/`setInterval` (with arguments, strings as code), `clearTimeout`/`clearInterval`, `requestAnimationFrame` (callbacks every 16 ms with a timestamp), `cancelAnimationFrame`, `requestIdleCallback`, `queueMicrotask`, `alert` and `confirm` (dialogs titled by the page's origin, their text cut at 20 lines; their last button stops the page's dialogs), `console` (log, info, warn, error, assert, count, time, group: `%s %d %o` formats), `location` and `history` (see "Navigation from scripts"), `navigator`, `performance.now()`, `innerWidth`/`innerHeight`, `scrollX`/`scrollY`, `scrollTo`/`scrollBy`, `matchMedia` (widths and heights), `getComputedStyle`, `atob`/`btoa`, `URL` and `URLSearchParams`, `MutationObserver` (child lists, attributes with their old values and filters, character data, subtrees; the records are kept in C and handed over after the change, at the end of the script that made it; changes made while the page is still being parsed are not reported, because the engine reports mutations only once the parse is over) |
| Network and storage | `fetch`, `XMLHttpRequest`, `Headers`, `Request`, `Response`, `AbortController`, `FormData`, `Blob`, `File`, `FileList`, `input.files`, `TextEncoder`/`TextDecoder`, cookies, `localStorage`, `sessionStorage`: see "Network and storage" below; `WebSocket`, `MessageEvent`, `CloseEvent`: see "WebSocket" |
| Not in this round | `EventSource`, `URL.createObjectURL` (blob: URLs), IndexedDB, workers, canvas, `prompt` (it logs and answers null), shadow DOM and custom elements, live collections (`children`, `getElementsBy...` return snapshots) |

## Navigation from scripts

Written from the WHATWG HTML standard (7.2.4 the Location interface, 7.4 session history). **`location`**: `href` (also
`window.location = ...` and `document.location = ...`), `assign`, `replace` (the entry is replaced, `history.length` stays), `reload`, and
setters for `protocol`, `host`, `hostname`, `port`, `pathname`, `search` and `hash`. A navigation a script starts happens after the script
returns (the page is never freed under its own script), except a **fragment navigation** (`location.hash = "x"`, a link to `#x`), which
happens at once in the same document: the URL and `location.hash` change, the page scrolls there, and `hashchange` follows as a queued task
(from `brc_pump`). **`history`**: `length`, `state`, `pushState` and `replaceState` (the document's URL changes without a load; the URL must be
the document's origin, a `file:` page's own path; the state is kept as JSON, which is what structured cloning keeps of plain data, at most
1 MiB, a function becomes null; at most 200 calls in 10 seconds, as Chrome allows, because each URL stays in the document's memory),
`back`, `forward` and `go(n)` (after the running script). Session history entries remember the document they belong to: going back and forth
between entries of the document on screen (pushState's, a fragment's) **loads nothing**, sets the URL and `history.state`, restores the
scroll position and fires `popstate` (then `hashchange` when only the fragment changed); any other entry is loaded. The browser's own Back
and Forward do the same. `history.state` survives a reload of its entry. `scrollRestoration` is always "auto". The engine gained
`web_doc_set_url` for this (the document's URL and the base URL links resolve against).

## Modules

`<script type=module>`, inline and external, and modules that scripts insert, through Kosuzu's `JSHostHooks.load_module`; written from the
WHATWG HTML standard (8.1.3 module scripts, 8.1.5 import maps, 13.2.7 "the end"). Kosuzu asks its host for a module's source synchronously,
the loader answers later, so `modules.c` **fetches a graph before it links it**: every module that arrives is scanned for what it imports
(`import ... from`, `import "x"`, `export ... from`, `import("literal")`; a small lexer steps over comments, strings, template literals and
regular expressions) and those are fetched side by side. When nothing is on its way, the graph is linked and run through a bootstrap module
(`import "<the script's module>"`) whose imports the hook answers from what arrived. An import the scan missed fails that attempt (Kosuzu keeps
nothing of a failed load: what it compiled stays compiled, nothing has run) and starts its fetch; the attempt is made again when it is there.
An `import()` of a module nobody fetched (a computed address) waits for it right there: the page stops meanwhile, and the wait does not count
against the script's budget. **Order**: module scripts without `async` run in document order after the document is parsed, before
`DOMContentLoaded` (which waits for them, and `load` after it); `async` ones, and those scripts insert, as soon as their graph is there.
**Specifiers**: `/`, `./`, `../` against the importing module (an inline module: the document's base URL), absolute URLs as they are, bare
ones (`vue`, `lodash/fp`) through the **import map**: `imports` and `scopes` from the `<script type=importmap>` elements (read when the first
module needs them; an earlier map's keys win), exact keys and prefixes ending in `/`. `import.meta.url` is the module's URL (an inline
module: the document's). Errors (a missing module, a syntax error, an unmapped bare specifier) are lines in the log; the page goes on.
**Fetching** (HTML 8.1.3.2, since 2026-12-08): every module, `<script type=module src>` included, is asked for in mode `cors` with credentials
`same-origin` (`core_fetch_module`: a module of another origin goes with `Origin` and without cookies), and runs only when its answer has a
2xx status, a JavaScript MIME type (`text/javascript` and the other essences HTML lists; a `file:` module's name must end in `.js` or `.mjs`)
and, from another origin, an `Access-Control-Allow-Origin` of `*` or the page's origin; else the log says which rule refused it.
Not done: `modulepreload`, import attributes (JSON and CSS modules), `integrity`, workers; classic `defer` scripts run before the module
scripts even when they come after them.

**The browser's log** is standard output (`browser: console log: ...`, `... warn: ...`, `... error: ...`): what pages print with `console`, every
uncaught exception (`Uncaught TypeError: x is not a function (at f (http://host/app.js:3:5))`), rejected promises nobody handled, alerts, and
what the browser stopped; **View > Page Log** shows its last lines in a window. The core keeps the last 256 lines (`brc_console_line`), which is what the host tests read.

**What a page's scripts cannot do to the browser.** Every entry into JavaScript (a script, an event handler, a timer callback, an animation frame)
has a **time budget**, 5 s (`BR_SCRIPT_BUDGET_MS`, `$BROWSER_SCRIPT_MS` for tests), and all the entries of one turn of the window's loop
(`brc_pump`: the parser's scripts, fetch callbacks, due timers) share one such budget; past it Kosuzu's interrupt stops the script with an error no
`try`/`catch` can catch, the log says "A script ran for more than 5000 ms and was stopped", the status line says that scripts are off for this
page, and from then on its timers, handlers and later scripts do not run (the page itself stays, and the next page runs its scripts normally).
The microtasks after each entry run in slices against the same deadline, so a promise loop is stopped too, and Kosuzu's array methods look at
the interrupt as its interpreter does (`indexOf` over `{length: 2 ** 53 - 1}` stops too). The runtime has a **memory limit**,
64 MiB (`BR_SCRIPT_MEMORY`, `$BROWSER_SCRIPT_MEMORY`): past it the script gets a `RangeError` it can catch, and the page goes on. At most 10 000
timers wait at once; an interval is at least 4 ms. A **navigation a page causes** (a link a script or the person clicks, a form, `location`) is
carried out by `brc_pump` after the event that caused it (`core_navigate_later`), so a page is never freed under its own code, and only if that
page is still on screen then; the time an `alert` dialog is open does not count against the budget. More in "What pages cannot do" below.

**How it fits.** `start_document()` in `core.c` gives the engine a `WebScriptHost` (`brs_host`) when it makes an HTML page's document, and
`brs_attach` runs the prelude. The engine calls `run_script` for every parser-inserted script (`js_eval` as a classic script, then the microtask
checkpoint) and `lifecycle` for `DOMContentLoaded` and `load`. `input.c` and `forms.c` hand the page its events (`brs_mouse`, `brs_key`,
`brs_event`) before they do the default action, and do it only when they return true. `brc_pump` runs the timers that are due
(`brs_run_timers`); `main.c` sets the window's tick from `brc_timer_wait` so that a timer is not late by more than the window's 10 ms. After
every entry into JavaScript the page is marked for layout and a frame is asked for: **re-layout after a change** is that and nothing more,
because Hatate knows what is dirty and recomputes styles and layout only then.

Nodes and wrappers: a node gets one wrapper (a Kosuzu host object whose opaque pointer is the `WebNode`) the first time a script sees it, kept
in the node's user pointer and pinned, so expandos and listeners stay with the node and `getElementById("x") === getElementById("x")`. Hatate
never frees a node while its document lives and the runtime dies with the document, so neither side can point at something gone. Listeners,
`on...` handlers, `classList`, `style` and `dataset` live in the prelude (weak maps keyed by the wrappers); the C natives (`N.*`) take the nodes
as explicit arguments and do one thing each with `web.h`.

## Network and storage

Branch `agent/browser-net` (2026-12-01). Written from the WHATWG Fetch, XHR and Storage standards and RFC 6265 (with the parts of its successor
draft, RFC 6265bis, that browsers apply); no other engine's code.

**Requests from scripts** (`net.c` and the prelude). `fetch()` with `Request`, `Response` (`text`, `json`, `arrayBuffer`, `bytes`,
`formData` (of a urlencoded body), `clone`, `ok`, `status`, `statusText`, `url`, `redirected`, `type`), `Headers` (guards: a page cannot set the forbidden request
headers, never sees `Set-Cookie`), bodies from strings, `URLSearchParams`, `FormData` (sent as multipart/form-data), `ArrayBuffer` and typed
arrays, `AbortController`/`AbortSignal` (also `AbortSignal.timeout`), data: URLs; `XMLHttpRequest` (asynchronous only: `open(..., false)` is an
InvalidAccessError, because a synchronous request would stop the page), `setRequestHeader`, `responseType` "" / "text" / "json" /
"arraybuffer", `getResponseHeader`, `getAllResponseHeaders`, `timeout`, `withCredentials`, `abort`, the readystatechange and progress events
(loadstart, progress, load, error, abort, timeout, loadend). Every request runs on the loader's threads and comes back through `brc_pump`, so
a page never waits for the network; at most 64 per page are in flight. The same-origin rule and CORS: mode `same-origin` refuses other
origins before anything is sent; mode `no-cors` allows GET, HEAD and POST with safelisted headers and gives the page an opaque response; mode
`cors` (the default) needs `Access-Control-Allow-Origin` naming the page's origin (or `*` when no credentials go; with credentials also
`Access-Control-Allow-Credentials: true`), sends a **preflight** (OPTIONS with `Access-Control-Request-Method` and `-Headers`) before a request
that is not simple, and exposes only the safelisted response headers and those of `Access-Control-Expose-Headers`. A refusal is a
`TypeError` for the page ("Failed to fetch") and a line in the log that says exactly what the answer lacked. Credentials: `omit`,
`same-origin` (the default; XHR: `withCredentials` false) and `include`. Redirects are followed by libhttp, and a request that a redirect
led from the page's origin to another is judged by where it ended: mode `same-origin` fails, `no-cors` becomes opaque, `cors` needs that
origin's permission (and from that hop on carries `Origin`); with `same-origin` credentials the hops to another origin go without cookies,
and SameSite is judged again at every hop, for subresources too. So an open redirect on a site does not let its pages read another.

**Cookies** (libhttp's `cookie.c`, one jar for every request of the browser, behind its own lock). `Set-Cookie` with `Expires`, `Max-Age`,
`Domain`, `Path`, `Secure`, `HttpOnly` and `SameSite` (Strict, Lax, None; a cookie without it counts as Lax), from every answer: pages,
subresources, `fetch`. Sent with every request whose URL they match, except: `Secure` ones only over https (and to localhost); a cross-site
request leaves Strict cookies home, and Lax ones too unless it is a top-level navigation with GET; `SameSite=None` needs `Secure`; a
cross-site subresource cannot set a SameSite cookie; an insecure origin cannot set or overwrite a `Secure` cookie; the `__Secure-` and
`__Host-` prefixes are enforced. `document.cookie` reads and writes the same jar without the HttpOnly cookies (a script can neither see,
set nor replace one). "Site" is a public suffix and one label more (`http_public_suffix`: the top-level domains and a short list such as `co.uk` and `github.io`), an address itself. The jar holds 600
cookies, 50 per domain (the oldest goes), 4096 bytes of name and value per cookie (a longer one is refused); an expiry is at most 400 days
away (RFC 6265bis 5.6.1).

**Cookies that outlive the browser** (`loader.c`, since 2026-12-08) are kept in `~/.config/kyouko/cookies.txt` (`$BROWSER_COOKIE_FILE`; set
and empty, nothing is kept: the host tests' default), one cookie per line, its fields separated by tabs after a comment line that names them:
domain, host-only (1: that host alone; 0: the domain and its subdomains), path, secure, http-only, same-site (default, none, lax, strict),
expires (seconds since 1970), name, value; a backslash, tab, newline or carriage return inside a field is written `\\`, `\t`, `\n`, `\r`.
**Why that format**: it is the cookies.txt of curl and wget with two columns more (HttpOnly and SameSite, which a browser cannot do without),
so a person who knows those reads it at once; a line per cookie can be read, grepped and deleted with any editor, and a damaged line costs that
cookie alone (it is skipped and counted in the log). **What is kept and the sweep**: only cookies with an expiry (a session cookie ends with the
browser, RFC 6265 5.3 step 3); an expired one is dropped when the file is read and never written; the jar drops expired ones before it makes
room. The file is written whole to a new file renamed over the old one (a crash leaves one of the two), readable by its owner alone (0600:
it holds the person's sessions), at most once a second while the jar changes and when the browser ends. Two browsers running at once each write what they have: the last to write wins. libhttp gained the public
`HttpCookie`, `http_jar_get`, `http_jar_put` and `http_jar_changes` for it.

**localStorage and sessionStorage** (`storage.c`). Per origin (every file: page shares the origin "file://"; data: and about: pages get a
SecurityError), with the `Storage` interface and named properties (`localStorage.counter = 1`, `delete`, `Object.keys`). sessionStorage lives
while the browser runs. localStorage is kept in `~/.config/kyouko/storage/`, one file per origin named by the origin with every byte outside
`[a-z0-9.-]` as `%XX` (`http%3A%2F%2F10.0.2.2%3A8080.json`), each holding **one JSON object of strings** with everything outside printable
ASCII as `\uXXXX`. Why that format: a person can read and repair it with any editor; it needs no format of our own and the parser is
small; one file per origin means one site's store cannot damage another's and forgetting a site is deleting a file; it is written whole to
a new file that is renamed over the old one, so a crash leaves the old store or the new one, never half; and it is written after every entry
into JavaScript that changed it, so a browser that is killed loses nothing a finished script stored. The quota is **5 MiB per origin**
(keys and values counted as UTF-16, two bytes a code unit, `$BROWSER_STORAGE_QUOTA` for tests); past it `setItem` throws a
`QuotaExceededError` (code 22) and stores nothing. A lone surrogate in a key or value becomes U+FFFD (the engine's API hands strings out as
UTF-8).

**Forms that post** navigate with their entries as an application/x-www-form-urlencoded body (also `form.submit()`), or, with
`enctype=multipart/form-data`, as multipart/form-data with their files (`forms.c`: the engine's entries as text parts, then a file part for
every file input of the form); a cross-site POST takes no Lax cookies. libhttp gained methods other than GET, request bodies, the Fetch
standard's method changes on 301/302/303 redirects, and a hook before every request (where the loader adds cookies and `Origin`).

**Blob, File and uploads** (the W3C File API, HTML 4.10.21.8; since 2026-12-08). `Blob` (parts of strings, buffers and Blobs, `type`,
`slice`, `text`, `arrayBuffer`, `bytes`), `File` (`name`, `lastModified`), `FileList`. `FormData` keeps Files (`append` and `set` take a
file name; a form's file input gives its chosen file, or an empty one without a name when none was chosen, as HTML says) and is sent as
multipart bytes, names and file names with `"`, CR and LF as `%22`, `%0D`, `%0A`. A Blob is a `fetch` or XMLHttpRequest body with its type;
`Response.blob()` and XMLHttpRequest's `responseType = "blob"` give one. A click on an `<input type=file>` asks the window for a file
(`BrHost.choose_file`: the toolkit's file dialog); the core keeps its path per input (input and change events), `input.files` reads it when
a script asks, and a form reads it when it is sent; a file is at most 32 MiB. A script's `input.click()` opens the dialog only within 5 s
of a click or key of the person (HTML's "transient activation"): a page cannot pop it up by itself.

Not done: `EventSource`, `URL.createObjectURL`, streaming bodies (`response.body`, `Blob.stream`), the CORS preflight cache,
the CORS check at every hop of a request that starts cross-origin (the final answer is checked) and the `Origin: null` of a redirect chain
that leaves and comes back, a refused redirect is still requested once (libhttp follows it before the check), `storage` events (there is one
window), IndexedDB, the file input's look (it is drawn as the engine draws it, without the chosen name), several files at once (`multiple`),
the order of the parts of a form sent without scripts (its files come after its text fields). A navigation counts as same-site for
SameSite (a link from another site takes Strict cookies along); a form that posts is judged against its page.

**Measured** (2026-12-01; not on the Dell). A script that makes 1000 elements (`createElement`, `className`, `classList.add`, `textContent`,
`dataset`, `appendChild` each, `js-build.html`): 44 to 64 ms on the host (WSL, the AddressSanitizer build of `browsertool`), **245 to 505 ms in QEMU**
(TCG on the development PC, which other agents were loading); reading them back with `querySelectorAll` and changing every hundredth: 12 to 17 ms
on the host, 21 to 36 ms in QEMU; 1000 more appended in 10 ms and the 2000 laid out and painted in 104 ms (host). Starting a page's
runtime (realm and prelude) is part of every HTML page's load. The stripped `browser` is 2.22 MB (1.17 MB before: Kosuzu is linked in), the
gzip'd `initrd.img` about 0.3 MiB larger; with the network round (fetch, XHR, cookies, storage) 2,270,168 bytes; with the 2026-12-08 round
(navigation, modules, the cookie file, uploads) 2,315,224 bytes; with the security round (agent/browser-fixes) 2,331,608 bytes; with
WebSocket (agent/browser-ws) 2,372,568 bytes (+40 KB: libhttp's client 23 KB of it, the browser's two files 10 KB, the prelude's class 7 KB).

## WebSocket

Branch `agent/browser-ws` (2026-12-15). Written from RFC 6455 (the protocol), the WHATWG WebSockets standard (the API) and RFC 6265bis
(the handshake's cookies); no other engine's or library's code. Two halves: **libhttp's client** (`user/lib/http/include/httpws.h`,
`src/ws.c`), which any program can use, and **the browser's API** (the prelude's `WebSocket`, `websocket.c`, `wsconn.c`).

**The protocol** (libhttp). The opening handshake over `ws:` and `wss:` (libtls, the certificate checked as `http_get` checks it, ALPN
`http/1.1`): `GET` with `Host`, `Upgrade: websocket`, `Connection: Upgrade`, `Sec-WebSocket-Key` (16 random bytes of the kernel's
generator in base64), `Sec-WebSocket-Version: 13`, `Origin`, `Sec-WebSocket-Protocol` and the caller's lines (checked as `http_get` checks
its own). The answer is read by libhttp's response parser (a 101 is a final answer without a body; what follows it is already frames) and
checked as RFC 6455 4.1 says: status 101 (anything else, a redirect too, fails: the WHATWG standard fetches with redirect mode "error"),
`Upgrade: websocket`, `Connection` naming `Upgrade`, `Sec-WebSocket-Accept` once and equal to base64(SHA-1(key + the GUID)) (SHA-1 is
written in `ws.c` from FIPS 180-4: it serves this check only), no `Sec-WebSocket-Extensions` (none is offered), and a subprotocol only one
that was offered (the browser also asks, as the WHATWG standard does, that one be chosen when some were offered). **Frames**: every frame
of the client is masked with a fresh key (four bytes of a 64-byte pool drawn from the kernel), lengths in their shortest form; a message
longer than 64 KiB goes in fragments of 64 KiB, so that a pong or a Close can go between them; control frames wait for the frame being
written, never more. **What a client must refuse** fails the connection with the code RFC 6455 7.4.1 names, after one try at a Close frame
with it: **1002** for an RSV bit, an unknown opcode, a masked frame from the server, a fragmented control frame or one past 125 bytes, a
continuation without a message or a new message inside one, a length not in its shortest form or with the top bit set, a Close frame of
one byte or with a code that may not be sent (below 1000, 1004 to 1006, 1015 to 2999, 5000 and above); **1007** for a text message or
a close reason that is not UTF-8 (checked as it arrives, across fragments: RFC 3629, no overlong forms, no surrogates, nothing past
U+10FFFF); **1009** for a message past the limit (seen in the frame's header, before its payload is read). **Ping** is answered with a pong
of the same data (a pong that has not gone yet is replaced by the newer one, 5.5.3). **Closing**: the side that starts sends a Close (a
code and a reason, or nothing), the other answers (the client echoes the server's code), the server closes TCP first and the client waits
for that at most 5 s; the connection is clean when both Close frames went before the end; the close code is the server's (1005: its frame
had none; 1006: none came). **Timeouts**: the name and the connection (20 s), the handshake from the connection to the end of the answer's
header in total, TLS included (30 s: a server that trickles its answer a byte at a time is cut there), the closing handshake (5 s); no idle
timeout (a WebSocket may be silent for hours). **Limits**: a message 16 MiB unless the caller says otherwise, the answer's header 64 KiB.

Three layers, as in `http.h`: the pure pieces (`http_ws_new_key`, `http_ws_accept_of`, `http_ws_request_build`, the answer's checks,
`http_ws_frame_header`, `http_ws_mask`, `http_ws_close_code_ok`, the incremental `http_ws_utf8`, and `HttpWsParser`, a push parser for
frames); a connection (`http_ws_open` resolves and connects, blocking with its timeouts; `http_ws_service` does everything after that
without ever waiting, so a thread polls the socket with descriptors of its own: `http_ws_poll_events`, `http_ws_timeout`, `http_ws_ready`
for bytes TLS has decrypted already; callbacks `on_open`, `on_message`, `on_closing`, `on_close`, in the order things happen); and blocking
use (`http_ws_connect`, then `http_ws_wait`). The browser's resolver lock is taken until the event "connecting to", which comes after the
name lookup.

**The API** (the prelude's `WebSocket`, `MessageEvent`, `CloseEvent`). The constructor resolves the URL against the document's base;
`http:` and `https:` become `ws:` and `wss:`; another scheme, a fragment, or subprotocols that are not tokens or come twice are a
`SyntaxError`; an https page cannot open `ws:` (**mixed content**: a `SecurityError` at once, which is what browsers do; the standard's
Fetch fails such a connection as blockable mixed content instead). `readyState` and the four constants, `url`, `protocol` (the server's
choice), `extensions` (always ""), `binaryType` ("blob" or "arraybuffer"; other values are ignored), `bufferedAmount` (it grows at once
with `send` and goes down only when the event loop turns, as the standard says; what is sent after the close stays in it for ever),
`send` of strings (UTF-8; a lone surrogate as U+FFFD), `Blob`, `ArrayBuffer`, typed arrays and `DataView` (the view's bytes), an
`InvalidStateError` while connecting; `close(code, reason)`: the code [Clamp]ed and 1000 or 3000 to 4999 (else `InvalidAccessError`), the
reason at most 123 bytes of UTF-8 (else `SyntaxError`), no body without a code; while connecting it fails the connection. **Events**:
`open`, `message` (`data`, `origin` the socket URL's origin, `lastEventId` "", `source` null, `ports` []; dropped once `readyState` is not
OPEN), `error` (only when the connection was failed: a refused handshake, a broken frame, the connection lost while open, the page's buffer
full, a `close()` while connecting, one of the browser's limits), then `close` (`code`, `reason`, `wasClean`);
`onopen`/`onmessage`/`onerror`/`onclose` and `addEventListener`, every event trusted. A failed connection writes why to the browser's log
("WebSocket connection to 'ws://...' failed: ..."), as other browsers' consoles do.

**The handshake's request** carries the page's origin as `Origin` ("null" for `file:` and `data:` pages) and the jar's cookies for the
`http(s)` form of the URL by the rules of a page's subresource: HttpOnly ones go (it is an HTTP request), SameSite Lax and Strict ones only
when the page is same-site with the server, Secure ones only over `wss:`; a `Set-Cookie` of the 101 goes into the jar with the same rules.

**What a page can make the browser hold** (`wsconn.h`): 16 connections that have not ended (the 17th fails at once: `error`, `close` 1006
and a line in the log), and 64 connection threads in the whole browser (a page that went leaves its own to end a connection attempt or a
closing handshake: a page that navigates again and again cannot pile them up); a message 8 MiB (1009); 32 MiB of messages that arrived
and that the page has not taken, whole or being put together: while the page is past it its threads stop reading, so TCP slows the
servers down, and when only unfinished messages fill it, the connection that needs more is failed with 1009; 16 MiB of messages waiting to go out for all its connections together (a `send` past it
closes that WebSocket, flagged full: `error`, `close` 1006, as the standard says); 256 events and 100 ms per turn of the window's loop
(the rest come in the next turns, so a flood keeps neither the window nor the page's 5 s budget busy), every one an entry into
JavaScript under the page's time budget. When a page goes (a navigation, the browser closing) or its scripts are stopped, its
connections close with 1001 (Going Away) on their threads and report nothing more.

**How it fits.** A connection is a thread of its own (1 MiB of stack, for TLS handshakes; the loader's four download threads are not
used): it polls its socket and a pipe through which the window's thread hands it messages, closes and "the page is gone", and libhttp does
the protocol. The records, the command queues and the events (one queue, in the order things happened) are guarded by the hub's lock,
which is taken before the loader's (the jar, the wake-up pipe), never after. Events wake the window through the loader's pipe; `brc_pump`
hands them to the page (`brs_ws_pump`) after the loader's events. A record lives until its thread has ended and the page has taken its
`close` event. `bufferedAmount` is bytes accepted by `send` less those libhttp handed to the network as of the last turn of the loop
(`http_ws_written`).

**The ports of other protocols** (the Fetch standard's "bad port" list, 2.9: SMTP, IRC, X11, file sharing and the rest) are never asked:
`new WebSocket` throws a `SecurityError` (as browsers do), and the loader refuses every request there before it connects (a `fetch`, a
subresource, a navigation, each hop of a redirect: an error page "That gate belongs to another shrine"), since a no-cors POST of text/plain
or a handshake could be read there as that protocol's commands (`br_port_blocked` in `urls.c`).

**Not done**: permessage-deflate (RFC 7692) and every other extension (every frame with an RSV bit fails the connection), WebSocket over
HTTP/2 (RFC 8441), proxies, a budget across pages (one page at a time is on screen; a page still loading in the background has its own),
`WebSocketStream`, `EventSource`. The `close` event's code after this side failed the connection is 1006 (RFC 6455 7.1.5: no Close frame came), while the Close frame it sent says 1002, 1007 or 1009. A
`send` larger than the 16 MiB budget is refused only by closing the socket (there is no backpressure in the standard's API). Nothing of
it has run on the Dell.

## What pages cannot do (the security review of 2026-12-08)

`docs/reviews/2026-12-08-browser.md` lists 21 findings; `tests/host/test_browser_review.py` has a test for each that a host test can show,
all passing since branch `agent/browser-fixes`. What the browser does now:

- **Pages change only through the event loop.** Every navigation a page causes is deferred to `brc_pump` and belongs to the page that asked
  (`nav_gen`): if another page is on screen by then, it is dropped, so a POST is never sent as the next page's, with its Origin and its
  SameSite=Strict cookies (F1, F3). Mutation records are kept in C and handed to the page's observers after the engine's tree operation has
  returned (`brs_leave`, `brc_pump`); the engine never calls page code from inside its own work (F2).
- **The C side checks what protects other sites**, whatever the prelude (which runs in the page's realm and can be rewritten) hands it:
  `brs_net_start` refuses unknown modes and credentials, a method that is not a token, CONNECT, TRACE and TRACK, the forbidden header names,
  CR, LF or NUL in a value, more than 100 fields or 8 KiB of them, and treats more than 1024 bytes of safelisted values as not simple (F6,
  F7), and its preflight asks for every name the request carries (a long list was cut before); libhttp refuses a request whose fields do not fit or are malformed instead of cutting it (`HTTP_E_REQUEST`, F4); a request that needs
  a preflight, and mode same-origin, may not be redirected to another origin (`stay_origin`, F5). The prelude's mode tables have no prototype.
- **Cookies**: a script cannot make the jar evict an HttpOnly cookie, nor an insecure origin a Secure one, to plant its own (F8); the
  `__Secure-` and `__Host-` prefixes are matched without case (F19).
- **The address field** shows a pending navigation only when the person started it; while a page's own navigation waits, it shows the page
  still on screen, with its lock (F9). A web page cannot navigate to `file:` (only a `file:` page or the person can) nor make the top level a
  `data:` document (F10, F20).
- **Limits**: one budget per turn of the loop, interrupt polls in Kosuzu's generic array loops, and a selector matcher that stops climbing
  when no ancestor can match (and a step limit for nested `:has()`), so a page without scripts cannot hang the style engine (F11); log lines
  are cut at 4096 bytes and a page's requests in flight carry at most 32 MiB of bodies (F12); `innerHTML` keeps the 2048-level limit
  `N.insert` has, and `cloneNode` copies without recursion (F13); the painter clamps the caret and the selection to the text it shows (F14).
- **Mixed content**: an https page loads no scripts, style sheets or `fetch`/XHR answers over plain http (pictures still come, F15).
- **Dialogs** are titled by the origin ("http://host:port says"), their text is cut at 20 lines and 1000 bytes, and kappa's message box is
  at most 600 pixels high (F16). An opaque response says `redirected` false (F17).
- **Public suffixes** (F18): libhttp's `http_public_suffix` knows the top-level domains and a short list of the common suffixes many sites
  share (`co.uk`, `com.au`, `co.jp`, `github.io`, `netlify.app`...; not the whole Public Suffix List): no cookie may name one as its
  `Domain`, and a site is such a suffix and one label more; a trailing dot (`evil.com.`) counts no label of its own.
- **Storage** (F21): all the stores the browser holds together have a quota of ten origins' worth (50 MiB), and each browser writes its
  own temporary file before the rename.

Not done from the review: the whole Public Suffix List, a budget over a sliding window (a page whose single timer takes 4.9 s each turn
keeps the browser slow, not stopped), styling and layout under a budget of their own, a disk quota for localStorage across sessions.

## Tests

Host (no QEMU; WSL on this PC): `python tools/hosttest.py discover -s tests/host -p "test_browser*.py" -v` (about thirteen minutes with the
sanitized builds; the first run compiles the libraries; 142 tests with the script, network, navigation, module, review and WebSocket files below,
all passing on 2026-12-15 (the scratch one skips without its file); 14 minutes on a loaded PC). `test_browser.py` has 63, in classes:

| Class | What |
|-------|------|
| `Samples` | the engine's sample pages through the real fonts and painter (pictures in `build/browser-pages/`), also at scale 2 |
| `Urls` | 20 typed addresses, `file:` URLs both ways, kinds, display forms |
| `Fonts` | `measure` equals libttf's width (through `ttftool`) at three sizes and four texts; family mapping; monospace cells; made-up bold and italic; metrics; bitmap fallback; painted ink matches the measured width at scales 1 and 2 |
| `Painting` | exact pixels of rectangles, solid borders and their diagonal joins, rounded corners, dashed/dotted gaps, outset shading, opacity, pictures (copied, shrunk, stretched), text colour, hi-dpi, shadows, clipping |
| `Hostile` | absurd pages (billion-pixel sizes, borders, radii, shadows, fonts, tables; a thousand nested groups; 200 KB values) under AddressSanitizer and UBSan at scales 1 to 3, and a document that hits its memory limit |
| `CoreSession` | stylesheet and pictures, links, back/forward, fragments, wheel and keys, scroll restore, find, selection and copy (drag, word, paragraph), the whole form (typing, caret keys, check boxes, radio buttons, select, text area, password, submit URL), Tab, cursors, text and picture pages, error pages, data: URLs, resizing |
| `Loader` | local HTTP servers: a page with a stylesheet and a picture, redirects and a loop, chunked and gzip bodies, a page shown while a slow body arrives, text/picture/other types, 404 with and without a body, garbage, a body cut short, a silent server (timeout), a refused port, the page size limit, ISO-8859-1, Stop |
| `Https` | a TLS server with test certificates (made with `cryptography`): verified page with its subresources; unknown authority and wrong name refused with the library's sentence; no root store |

Scripts (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_js.py" -v` (about five minutes; 15 tests in `Pages` and `Speed`):
the counter button, the to-do list (typed into, Enter, marked, removed), the form checked by its submit handler (refused, then sent with the
changed select and check box), the `setTimeout`/`requestAnimationFrame` animation (positions and pixels), scripts that throw (each error in the
log with its place), a script that loops for ever and a timer that does, a microtask flood, the memory limit, `--no-js`, the DOM checks page
(`js-dom.html`: about 190 self-checking assertions over the document, nodes, attributes, `classList`, `style`, `getComputedStyle`, forms,
URL, events, timers, `DOMContentLoaded` and `load`), events, keys, links and the order of inline, blocking, `defer` and `async` scripts,
scripts that scripts insert, `javascript:` addresses, hostile scripts (recursion, cycles, recursion through `click()` and `dispatchEvent`, a
node removed during its own event, a 3000-level tree (refused past 2048 levels), an element asked for its box and style after its removal, 12 000 timers, garbage styles and handlers, two submissions) under AddressSanitizer, and
the speed of building 1000 elements. The session commands for scripts are `js CODE`, `console`, `run MS`, `keyup`, `noscript`, `elapsed`
(and `pause MS`: time passes with nothing pumped, so the loader's threads run ahead of the window).

Network and storage (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_net.py" -v` (17 tests, about 90 s). Two local servers
stand for two sites (A at 127.0.0.1, the page's origin; B at localhost, another site) and record every request, so the tests check what went
over the wire as well as what the page saw. `Fetch`: JSON, the status and headers, a 404; a form posted with `fetch` as multipart and as
urlencoded; JSON with a forged `Cookie` header (dropped); the CORS refusals and permissions (no `Access-Control-Allow-Origin`: a
`TypeError` and the log line; allowed, with only the exposed headers visible; `*`; a PUT whose preflight goes first; a preflight that says
no, and the request never sent; mode `same-origin` refused before any request; `no-cors` opaque; `*` with credentials refused); abort, a
`file:` URL refused, a POST that a 303 turns into a GET, a data: URL, TRACE refused, `TextEncoder`/`TextDecoder`; an open redirect on
the page's own origin that leads to B (read refused without B's permission, `same-origin` mode refused, `no-cors` opaque, XHR's error
event; allowed by `*`, with `Origin` sent and no cookies; with credentials B's SameSite=None cookie goes and its Lax one does not).
`Forms`: a form that
posts, by its button and by `form.submit()`. `Xhr`: the ready states, a JSON response, headers, a POST, the abort events, a cross-origin
error, a timeout, a synchronous request refused. `Cookies`: HttpOnly cookies hidden from `document.cookie`, neither set nor replaced by
scripts, sent with requests; SameSite in a cross-site fetch with credentials (None with Secure kept, Lax refused, the page's own cookies
not sent); `same-origin` credentials send no cookies to another origin. `Storage`: a localStorage counter across two runs of the browser
(the file's name and JSON checked), sessionStorage and its named properties, the quota (QuotaExceededError, code 22, nothing stored), a
data: page's SecurityError. `Hostile` (under the sanitizers): 100 fetches at once (64 go, 36 are refused at once), 1000 cookies from a
script (50 kept), an oversized cookie, a 100 000-unit item that starts with a lone surrogate, an abort while a preflight runs. `CookieFile`:
the cookies with an expiry kept and sent again by the next start (not the session ones, not the expired ones), the file's fields, the 400-day
cap, a hand-edited file with an expired cookie and damaged lines. `Uploads`: Blob and File, FormData with files (a quote in a file name,
every byte value), a Blob body, `Response.blob()` and `responseType = "blob"`, a form with `enctype=multipart/form-data` that sends a chosen
file (browsertool's `pick PATH` answers the click on the file input) and one without. The host tests keep localStorage in
`build/host-browser-wsl/storage` unless a test names its own folder, and no cookie file unless a test names one.

Navigation (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_nav.py" -v` (6 tests): `location.href`, `assign`,
`replace` (no new entry) and `reload` (what the server was asked), the URL parts' setters, `window.location` and `document.location`; a
hash change with `hashchange` and the scroll, back with `popstate` and `hashchange`, nothing loaded again; `pushState`, `replaceState`,
back, forward and `history.go` with `popstate` and the right states, links resolved against the pushed URL, nothing asked of the server; a
state kept across a reload; another origin, a function as state, a bad URL and the 200-call limit refused; a login flow as sites write it
(the form sent with `fetch`, an HttpOnly cookie, then `location.href` to the page that needs it, and back).

Modules (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_modules.py" -v` (6 tests): a graph with an import map
and a scope run in document order with an inline module, before `DOMContentLoaded` and `load`, each module fetched once and nothing that
comments, strings, template literals or regular expressions mention; `import()` prefetched, computed and missing; a syntax error, an unmapped
bare specifier, a missing import and a cycle; modules that scripts insert (inline and `src`, with `load`); `ModuleRules`: a module served
as text/plain (and one as application/octet-stream in a graph) is not run, one of another origin without `Access-Control-Allow-Origin` is
not run (as `<script type=module src>`, in a graph and through `import()`) and one with `*` is, every such request with `Origin` and without
cookies.

The security review (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_review.py" -v`: one test per finding a host
test can show (see "What pages cannot do"), plus `NativeChecks` (the C side of `N.netStart` given what a rewritten prelude could hand it,
and a preflight that asks for every name) and `StorageAcrossOrigins`; all ordinary passing tests.

WebSocket, the protocol (host): `python tools/hosttest.py discover -s tests/host -p "test_websocket.py" -v` (19 tests, about 3 minutes;
`tests/host/wstool.c` is libhttp's client under AddressSanitizer and UBSan, `tests/host/wsserver.py` the tests' own server, Python's standard
library only, which records every frame). `Rfc6455`: the accept value of section 1.3 (and SHA-1 and base64 against Python's for keys of every
length), keys of 16 fresh bytes, the frames of section 5.7 byte for byte (and the length forms at their edges), the parser on those frames
whole and byte by byte with a ping between fragments, 19 frames a client must refuse each with its code and words, the UTF-8 check in two
pieces against Python's decoder (80 samples), 12 000 random and broken streams of frames in random pieces under the sanitizers (`wstool
fuzz`: what the parser hands on keeps its promises), the request of section 4.1, 16 answers checked (4 accepted, 12 refused with their reasons),
the subprotocol lists. `Connections`: echo of text, binary, an empty message and 200 000 bytes (sent as four masked fragments, back whole);
the server's fragments with a ping between them (the pong goes between them too); ping and pong both ways; close codes both ways (4000
with a reason, the server's 4001, an empty Close answered with an empty one, 1001 after a message); 14 broken frames from the server, each
failing the connection with 1002 or 1007 (what the server got back), and a message past the limit with 1009; refused handshakes (403, a
wrong accept, no Upgrade, no Connection, an extension, a subprotocol nobody offered, two accepts, a required subprotocol not chosen, nobody
listening, a name that does not resolve, another scheme, a fragment, a subprotocol twice); a server that never answers and one that
trickles its answer (the 1.5 and 2 s deadlines), one that answers late but fine, one that never answers the Close (1006, not clean, not
failed, after 1 s), one that drops the connection (failed); the Origin and the caller's header lines, a malformed line refused; `wss:` with
a test CA (echo of 100 000 bytes) and refused with another CA.

WebSocket, the API (host): `python tools/hosttest.py discover -s tests/host -p "test_browser_ws.py" -v` (11 tests, about 10 minutes the first time: browsertool is built). `Api`: messages both
ways in order (`open`, text with a CJK character, a Blob while `binaryType` is "blob", then ArrayBuffers of an ArrayBuffer, a typed array's
slice and a Blob, an empty text; `close` with the code and the clean flag; the server checked: masked frames, the page's `Origin`, the Close
code and reason); the exceptions the standard names (`SyntaxError` for a scheme, a fragment, subprotocols twice or not tokens;
`InvalidStateError` for a send while connecting; `InvalidAccessError` and `SyntaxError` for close codes and reasons; `http:` taken as
`ws:`); the server's close code, a broken frame, a refused handshake, a dropped connection, nobody listening and a close while connecting
(each an `error` before a `close` 1006); `bufferedAmount` (at once, later, after the close); a navigation closes with 1001. `Cookies`: the
handshake carries the page's cookies (HttpOnly and Strict ones too) and its origin, another site's handshake none of them, and the 101's
`Set-Cookie` lands in the jar. `Security`: an https page refuses `ws:` (`SecurityError`) and opens `wss:`; `wsopen` (browsertool) shows that
the C side refuses mixed content, a fragment, another scheme and subprotocols twice without the prelude; a certificate the roots do not know
fails the connection. `Ports`: a WebSocket to port 25 is a `SecurityError`, a no-cors POST there a `TypeError` without a connection, a
navigation there an error page of its own, and the C side refuses port 6667 without the prelude. `Budget`: 16 connections open and 4 fail
at once, then closed they make room; a message of 9 MB fails with 1009; 3000 messages of a flood arrive in order; 200 messages for a handler
that takes 30 ms each (6 s of work, more than the 5 s budget of one turn) all run, handed over 100 ms at a time.

QEMU: `python tools/qemu-slot.py --slots 3 -- python tests/run_all.py browser_websocket` (2 tests, about 15 s each in a guest):
`browser_websocket_echo_fragments_close_and_errors` (a page served by the host opens six WebSockets to the tests' own server on the host:
echo of text and binary, fragments with a ping, 300 000 bytes both ways, the server's close code, a broken frame failed with 1007, a slow
server; its box turns green and the server's records are checked: masked frames, the page's Origin, the Close codes, the pong) and
`browser_websocket_wss_with_the_guests_roots` (`wss:` with a CA fetched into the guest, and refused without roots).

QEMU: `python tools/qemu-slot.py -- python tests/run_all.py browser_` (about six minutes): `browser_modules_navigation_and_kept_cookies` (a
module with an import map turns a box green; signing in with `fetch` sets a lasting cookie and `location.href` goes home, where `pushState`
changes the address; after Ctrl+Q and a new start the cookie comes back from `~/.config/kyouko/cookies.txt`),
`browser_net_fetch_cookies_and_storage` (a page
served by the host fetches JSON and posts its form with `fetch`, each turning a box a colour the test looks for; the HttpOnly cookie goes
with the post but is not in `document.cookie`; a localStorage counter survives Ctrl+Q and a new start of the browser),
`browser_js_counter_todo_and_form` and
`browser_js_timers_errors_and_runaways` (the same pages served over HTTP, clicked and typed into through the real window, checked by the
pixels and the log), and `browser_http_pages` (a page with a picture, a link
clicked, back, Page Down to the bottom, an address typed, find in page, a form submitted), `browser_files_text_and_pictures`, `browser_start_page_and_menus` (the start page; the Help menu opens over the toolbar and leaves nothing behind),
`browser_window_resize_and_paint_speed` (maximise; paint statistics from the trace), `browser_hidpi_paints_natively` (2560x1440: the text has
edges at every screen pixel), `browser_https_and_the_certificate_check` (a CA fetched into the guest; refused with roots that lack it and with none; every start names its roots with `SSL_CERT_FILE`, so a store the image ships changes nothing), `browser_internet` (optional, see "Measured").
`python tools/hosttest.py tests.host.test_browser.Scratch` runs the session script in `build/browser-scratch.txt` (commands: the header of
`tests/host/browsertool.c`), the quickest way to look at a page.

### Measured (2026-11-03, QEMU with TCG on the development PC; the Dell has not run it)

- Paint of a page into the window surface: 4 to 23 ms on average, 59 ms the worst frame, for the engine's article page and the test pages
  (the whole viewport is repainted when anything changes; there was no need for partial repaints). The browser logs this with `--trace`.
- `browser` is 1.07 MB stripped (the engine is most of it); the initrd grew from 15.5 to 16.1 MiB (the build prints 16.5 MiB with the kernel; the
  push limit is about 21 MiB).
- A whole session through HTTPS in QEMU (boot to loaded page): the browser QEMU groups take 15 to 25 s each.
- Real pages (`browser_internet`, optional: needs internet and the `certifi` package; QEMU's user networking reaches the real internet): example.com loads over TLS 1.3 with the
  lock; `expired.badssl.com` is refused with "the certificate ... expired on 2015-04-12 23:59:59 UTC; the clock says ...". www.gnu.org renders properly (logo, menu bar,
  headings, links). en.wikipedia.org loads (title, header, contents box, scroll bar) but its layout is rough (flex, grid, sticky and script-dependent parts of the engine; the first
  paint takes about a second in QEMU, almost all of it the engine's layout of a large page): what the engine lacks is in docs/WEB.md.

## Limits and known gaps

- No `<iframe>`, `<video>`, `<canvas>`, SVG, `@font-face`, CSS transforms, animations or transitions (the engine's list, docs/WEB.md); GIFs show their first
  frame; WebP and SVG pictures show a broken-picture box. Modules, the cookie file and uploads are there (see "Modules" and "Network and storage").
- Back and reload ask for a form's result again with GET. No HTTP authentication, no proxy, no downloads to disk (a file the browser cannot show is refused
  before it is read: "Kyouko can only echo pages").
- One window, one page, no tabs; no bookmarks; no zoom (the engine has a device scale, not a CSS zoom); no print; no "view source".
- The root store is `/Hakurei/etc/ssl/cacert.pem`. Since `b0bb254` on `main` the image build puts the owner's bundle there from `assets/local/ssl/cacert.pem`
  (git-ignored), so https works after every start of an image built where that file exists; otherwise every https page is the "no list of trusted voices"
  error page (and `SSL_CERT_FILE` can name a bundle elsewhere).
- Opacity is approximated (every item inside a group is drawn with the group's alpha, so overlapping children show through each other);
  a rounded clip clips to its rectangle (a rounded avatar is a square); text selection inside fields is by keyboard only; a text area has no
  mouse selection; the select list is not scrollable by wheel; the clipboard carries 1000 bytes (the Fairies protocol).
- Characters the font lacks (accents, ©, euro, all of Japanese) come from the 8x16 bitmap font or show a box until the fonts get wider coverage
  (the font specification); a CJK fallback face would plug into `fonts.c` as one more slot.
- A decoded picture is decoded in the window's thread the first time it is painted (a 1920x1080 JPEG takes 0.4 to 0.7 s in QEMU).
- `https` to `http` redirects are followed (libhttp warns in the log only); http pictures on https pages are allowed (scripts, style sheets and fetch over http are not).

## Changes outside the browser's own files

WebSocket round (2026-12-15, `agent/browser-ws`): libhttp gained `httpws.h` and `src/ws.c` (the client, "WebSocket" above), two error
codes (`HTTP_E_WS_HANDSHAKE`, `HTTP_E_WS_PROTOCOL`, with their `http_strerror` sentences) and a private header (`src/httpint.h`) through
which `ws.c` checks its caller's header lines with `client.c`'s `http_fields_ok` (it was static); `http_get` is unchanged.
`tests/host/test_browser.py` builds `wsconn.c` and `websocket.c` (its GLUE list), `tests/host/browsertool.c` has `wsopen`. docs/TLS.md
(libhttp's own page) was not changed this round: a pointer from its "Using libhttp" to "WebSocket" here would help.

Round of 2026-12-08 (`agent/browser-next`): libweb gained `web_doc_set_url` (web.h, parser.c: the document's URL and its base change
without a new document, for fragment navigations and `pushState`); libhttp gained the public `HttpCookie`, `http_jar_get`, `http_jar_put`
and `http_jar_changes`, and caps an expiry at 400 days (cookie.c, http.h; docs/TLS.md says so). Kosuzu needed no change: its
`load_module` and `import_meta` hooks were enough.

Network round (2026-12-01, `agent/browser-net`): libhttp (`user/lib/http`) gained `HttpOptions.method`, `body`, `body_len` and
`on_request` (header lines added before each request, redirects included), the Fetch standard's method changes on 301/302/303 redirects,
and `http_request_build` leaves out its `Accept: */*` when the caller sends one. Its cookie jar was rewritten for HttpOnly, SameSite, the
name prefixes and the Secure rules (`HttpCookieContext`, `http_jar_set_ctx`, `http_jar_header_ctx`), 600 cookies in an array that grows.
For other programs (`https_get`) the plain calls work as before, except that cookies now follow those rules (a `Secure` cookie from plain
http is refused, `SameSite=None` needs `Secure`). libhttp's tests pass (`HttpParsing`, `HttpUrls`, `Cookies`, `HttpClient` in
`tests/host/test_tls_vectors.py`, where `Cookies.test_rules_browsers_added` is new: the Secure, SameSite=None, prefix, control-character
and per-domain rules); docs/TLS.md describes the new parts. A race older than this round was found by the suite and fixed in
`core.c`: when the window took a page's headers only after its body had broken off, the result already said "failed" and the page became
an error page instead of what had arrived (`Loader.test_a_server_that_misbehaves` now forces that order with the session command `pause`).

Phase 2 (2026-12-01): `user/lib/web` gained `web_doc_resolve_url`, `web_url_resolve` and `web_form_submit` (web.h, url.c, forms.c), and
removed nodes no longer keep pointers into freed layout and style memory (dom.c, layout.c, boxes.c, parser.c, webint.h; docs/WEB.md
"Memory model"); the engine's suite passes. `tests/host/test_browser.py` builds Kosuzu and libc's `netconn.c` (libhttp needs it since
`896c0de`, which had broken this build), checks its sources once per process, counts the font files `fonts.c` really loads, and expects
a `javascript:` address to run in the page. The manual page says what scripts can do.

Phase 1:

- `user/bin/hakurei-shell/launch.c`: one line (the start menu entry "Kyouko's Browser", icon KI_TORII). `desktop.c`: one entry in the desktop icon list ("Browser").
- `user/lib/web/src/layout.h`: `to_unit()` clamps lengths to +-2^28 layout units (4.2 million CSS pixels). The hostile page test found a signed overflow
  in layout (`layout.c:705`) from `left:-1000000000px`; the engine's own suite (`test_web.py`) still passes (18 tests, 2 skipped for the optional html5lib/WPT downloads).
  The regression test is `Hostile` in `tests/host/test_browser.py`.
- `user/lib/http/include/http.h`, `src/parse.c`: a header field may now be as long as a line (8 KiB; it was 4 KiB). Loading the real Wikipedia page failed with
  "a header field longer than 4 KiB": its Content-Security-Policy is 4.5 KiB. libhttp's own host tests pass with the change (12 of 12 in `HttpParsing`,
  `HttpUrls`, `Cookies`, `HttpClient`); the regression test is `Loader.test_long_header_fields_as_real_servers_send_them` (6000 bytes load, 9000 stay refused). docs/TLS.md names the new limit.
  *Not mine, found on the way:* `tests/host/test_tls_vectors.py` no longer builds on `main` (its source list globs all of `user/lib/sshcrypto/src`, and the ssh client's
  `sshc_*.c` files include the OS's `crypto.h` and `gensokyo.h`); restricting the list to `curve25519.c`, `sha512.c`, `chachapoly.c` (all libtls needs) fixes it, as in `tests/host/test_browser.py`.
- `initrd/ScarletDevilMansion/share/patchouli/1/browser.pw`: the manual page (the `manual` group passes with it).
- `docs/STATUS.md`: a Browser row, and the Web engine row no longer says there is no browser.

## State when paused / how to resume

**WebSocket round of 2026-12-15, branch `agent/browser-ws`:** "WebSocket" above is what exists: libhttp's RFC 6455 client (`httpws.h`)
and the WHATWG API in the browser, with the host tests (`test_websocket.py`, `test_browser_ws.py`) and the QEMU tests
(`case_browser_ws.py`); nothing of it has run on the Dell. What would come next for it, most first: (1) permessage-deflate (RFC 7692),
which most servers offer: a client may send every message uncompressed (RSV1 clear) and only has to inflate the server's compressed ones
(raw DEFLATE with the 00 00 FF FF tail put back), which libz does already, so the work is the offer and its parameters in the handshake and
RSV1 in the parser; (2) a budget across pages; (3) `EventSource` (server-sent events) on the same
thread-per-connection pattern, which many sites use where they need no WebSocket. Seen on the way, not this round's: the budget of a
turn of the loop counts the C work of that turn too (the parse and layout `brc_pump` does before the page's lifecycle events), so on a
heavily loaded PC with a 1 s test budget (`$BROWSER_SCRIPT_MS`) a page's first turn spent it before any script ran and scripts were off
for that page; with the default 5 s it did not happen in any run.

**Security round of 2026-12-08, branch `agent/browser-fixes`:** the review's 21 findings are fixed ("What pages cannot do"), module scripts
are fetched in mode cors with the MIME type check, and `test_browser_review.py` is a suite of ordinary passing tests; the host tests
(`test_browser*.py`, Kosuzu's, Hatate's and libhttp's) and the QEMU group `browser_` (11 tests; the alert now says "http://10.0.2.2:port
says") pass; nothing of it has run on the Dell. Seen on the way, not this round's: with scripts on, a `<noscript>` element's text is drawn
(HTML hides it; Hatate's UA sheet has no rule for it). What is left of the review's kind, most first: (1) a budget over a sliding window (one 4.9 s timer per turn keeps the browser slow; a page's own animation
frames likewise) and styling and layout under a budget of their own; (2) the loader's responses in flight (64 fetches of up to 8 MiB each
are held outside the page's 64 MiB) and a disk quota for localStorage across sessions; (3) the whole Public Suffix List, the CORS check at
every hop with a new preflight after a redirect (today the hop is refused), and a navigation from another site judged cross-site.

**Round of 2026-12-08, branch `agent/browser-next`:** "Navigation from scripts", "Modules", the cookie file and the uploads ("Network and
storage") are what exists; the host tests (`test_browser*.py`) and the QEMU groups `browser_` and `manual` pass; nothing of it has run on
the Dell. What blocks the next real sites now, most first: (1) **the page's look while it works**: CSS the engine lacks (grid, transforms,
transitions, `@font-face`; docs/WEB.md) is what real sites trip on once their scripts run; (2) **workers** (`new Worker`: many apps start one,
and a module graph cannot run without its worker); (3) `URL.createObjectURL` and blob: URLs (image previews before an upload), a file
input that shows its chosen name and `multiple`; (4) smaller: a navigation from a link on another site judged cross-site (Strict cookies),
the CORS check at every hop, a preflight cache, CORS for modules of another origin, the classic `defer` scripts in order with the modules.

**Network round, 2026-12-01, branch `agent/browser-net`:** (1 to 3 were done on 2026-12-08) "Network and storage" above is what exists; the host tests (`test_browser*.py`)
and the QEMU groups `browser_` and `manual` pass; nothing has run on the Dell. What blocks the next real sites now, most first: (1)
**navigation from scripts** (`location.href = ...`, `location.assign`/`replace`/`reload`: today they only log; `brc_navigate` already
waits for the script to return, so it is mostly a native), which many logins need after their `fetch`; (2) **modules** (`type=module`,
see below); (3) **cookies that last** (the jar is in memory: a login ends with the browser; a file per user in `~/.config/kyouko`, written
as storage is, with the session cookies left out) and `Blob`/`File`, file uploads and multipart forms without scripts; (4) smaller: a
navigation from a link on another site judged cross-site (Strict cookies stay home; `brc_go` and links would need telling apart), the CORS
check at every hop (libhttp would ask the loader before it follows a redirect), a preflight cache.

**Phase 2 (scripts), 2026-12-01, branch `agent/browser-js`:** "Scripts" above is what exists; the host tests (`test_browser*.py`) and the QEMU
groups `browser_` and `manual` pass. What blocks the next real sites, most first (1 and 2 were done in the network round): (1) **network requests from scripts**: `fetch` and
`XMLHttpRequest` on the loader's threads (a promise settled from `brc_pump`, as `brs_fetch_done` does for inserted scripts), and with them
POST and a cookie jar (below); (2) **storage** (`localStorage` kept per origin under `~/.config`), whose absence makes many scripts stop at
their first line; (3) **modules** (`type=module`, Kosuzu has them: `JSHostHooks.load_module` over the loader is the missing piece, asynchronous
because the loader is). Smaller: `location.href = ...` and `history.pushState`
(navigation from scripts; `brc_navigate` already defers it), live `HTMLCollection`s, a `prompt` dialog, `mouseover`/`mouseout`,
CSS transitions, `IntersectionObserver`/`ResizeObserver`, `TextEncoder`, `crypto.getRandomValues`.

State on 2026-11-03: everything above is committed on `agent/browser` (not pushed, as the rules say) and passes: the host tests (60), the engine's suite, and
the QEMU groups `browser_` (6 tests) and `manual`. Nothing has run on the Dell. The merge into `main` needs only a `git merge`: the shell edits are
two lines, everything else is new files.

**Next steps, most valuable first:**
1. **Try it on the Dell** after the merge: `browser https://example.org/` needs `/Hakurei/etc/ssl/cacert.pem` and a clock that `sntp` has set (docs/TLS.md); look at
   `browser --trace` output for the paint times, and at the hi-dpi scale on the owner's monitor (checked only in QEMU).
2. **JavaScript**: done in phase 2 (see "Scripts"); what comes next for it is there and in the report of `agent/browser-js`.
3. **POST and cookies**: done in the network round (see "Network and storage"); what comes next is in that round's paragraph above.
4. Smaller: tabs, a bookmarks page, zoom (a CSS zoom in the engine), the `cacert.pem` persistence, a CJK fallback face, rounded clips, mouse selection in text areas,
   saving what the browser cannot show to `~/Downloads`, animated GIFs through `img_anim_next`, `<meta http-equiv=refresh>`.

**Things worth knowing when changing it.** Tests that start the browser need `text` on the kernel command line and `net=True`; the first window's content is
at (44, 56) and the page starts 58 pixels below (menu 24, toolbar 34). The menu titles are narrower in Gensokyo Sans than in the bitmap font (Help starts at x = 200
instead of 227), so the tests click inside the title in both layouts (x = 236). A click in a QEMU test can miss when a PS/2 mouse packet is lost on a busy PC:
the steps that depend on one aim again (`click_until` in `tests/case_browser.py`). `BROWSER_TIMEOUT_MS`, `BROWSER_MAX_DOC_BYTES` and `BROWSER_FONT_DIR` are knobs for
tests only. The engine's display list is valid only until the next layout or paint call: the core never keeps one (`page_control_geom` paints the control's
small rectangle when it needs a control's geometry). In a Git Bash heredoc a backslash in Python source is eaten: write test code with the editor tools.

## Seen on the Dell (2026-11-03, build `8c43292`)

Driven through VNC (`tools/vncshot.py`): a terminal opened with Ctrl+Alt+T, `browser https://example.com/`, then the address field (Ctrl+L) for `https://www.wikipedia.org/` and `https://expired.badssl.com/`, at 2560x1440 (ui scale 2, the page drawn natively).
example.com and the Wikipedia portal load over TLS with the certificate checked against the shipped bundle (lock icon in the address bar; the portal shows its globe, the language list with the article counts and the search box). What is wrong there: the Chinese, Japanese, Russian, Arabic and Hindi language names are boxes (the face has no glyphs
for them), and the accented Latin letters (ç, ñ, ê, í) come out as small bitmap cells beside the proportional text (the face has no Latin-1 composites yet): both are font work (docs/TTF.md), not the browser's. The expired certificate is refused with the in-theme page ("That voice is not who it claims to be"), the library's exact sentence and no way to continue.
After the three pages the Dell was idle again (35 C, 3.5 W). Not tried on the Dell: forms, find, long pages, downloads of large pages, the Help menu.

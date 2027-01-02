const input = document.querySelector('input');
const sections = [...document.querySelectorAll('section')];
const files = [...document.querySelectorAll('.file')];
const packed = sections[0]?.hasAttribute('data-part');
const compact = packed || !!document.querySelector('pre[data-raw]');
const statusLine = document.getElementById('empty');
const publicHeader = 'include/' + document.querySelector('h1').textContent + '.h';
const home = sections[files.findIndex(a => a.textContent === publicHeader)] || sections[0];

const browse = document.getElementById('browse');
const expand = label('button', 'Full width');
expand.id = 'expand-nav';
expand.setAttribute('aria-controls', 'browse');
document.querySelector('.tools').prepend(expand);
function expandNav(wide) {
    document.body.classList.toggle('expanded', wide);
    expand.textContent = wide ? 'Restore sidebar' : 'Full width';
    expand.setAttribute('aria-pressed', String(wide));
}
expandNav(false);
expand.onclick = () => expandNav(!document.body.classList.contains('expanded'));
document.addEventListener('keydown', event => {
    if (event.key === 'Escape' && document.body.classList.contains('expanded')) {
        expandNav(false);
        expand.focus();
    }
});
const groups = {
    Packages: [], Modules: [], Classes: [], Interfaces: [], Structs: [], Unions: [],
    Enums: [], Sections: [], Functions: [], Methods: [], Fields: [], Properties: [], Files: []
};
const categories = {class: 'Classes', interface: 'Interfaces', struct: 'Structs',
    union: 'Unions', enum: 'Enums', section: 'Sections', function: 'Functions', method: 'Methods', field: 'Fields', property: 'Properties'};
const modules = new Map();
const bySection = new Map();
let pkg;
for (const child of browse.children) {
    if (child.tagName === 'H3') {
        pkg = {name: child.firstChild.textContent.trim(), version: child.querySelector('em').textContent, items: []};
        groups.Packages.push(pkg);
    } else if (child.matches('.file')) {
        const path = child.textContent;
        const section = document.getElementById(child.hash.slice(1));
        const folder = path.includes('/') ? path.slice(0, path.lastIndexOf('/')) : '.';
        const key = pkg.name + '/' + folder;
        if (!modules.has(key)) {
            const entry = {name: folder, context: pkg.name, items: []};
            modules.set(key, entry);
            groups.Modules.push(entry);
            pkg.items.push(entry);
        }
        const file = {name: path, context: pkg.name, id: section.id, symbols: []};
        groups.Files.push(file);
        modules.get(key).items.push(file);
        bySection.set(section, file);
        function symbol(kind, name) {
            const id = section.id + 'S' + (file.symbols.length + 1);
            const entry = {name, id, context: path, kind};
            file.symbols.push(entry);
            groups[categories[kind]].push(entry);
        }
        if (section.hasAttribute('data-symbols')) {
            for (const [kind, name] of JSON.parse(section.dataset.symbols)) symbol(kind, name);
            delete section.dataset.symbols;
        } else if (packed) {
            for (const token of section.dataset.names.split(' ')) {
                if (!token) continue;
                const split = token.indexOf(':');
                if (split < 0) symbol('function', token);
                else symbol(token.slice(0, split), token.slice(split + 1));
            }
        } else {
            for (const article of section.querySelectorAll('article')) {
                symbol(article.querySelector('em').textContent, article.querySelector('strong').textContent);
            }
        }
    }
}

for (const entries of Object.values(groups)) {
    entries.sort((a, b) => a.name.localeCompare(b.name));
}
const reader = document.createElement('div');
reader.id = 'reader';
reader.hidden = true;
document.querySelector('main').append(reader);
// Offer name-based navigation only when there is a single candidate.
const typeLinks = new Map();
for (const type of [...groups.Classes, ...groups.Interfaces, ...groups.Enums, ...groups.Structs, ...groups.Unions]) {
    typeLinks.set(type.name, typeLinks.has(type.name) ? null : type.id);
}
const local = document.createElement('div');
local.id = 'local';
const list = document.createElement('div');
browse.replaceChildren(list, local);

function label(tag, text) {
    const node = document.createElement(tag);
    node.textContent = text;
    return node;
}

// Small, self-contained outlines keep file:// documentation usable offline.
const glyphs = new Map(Object.entries({
    class: 'M8 1 14 4.5V11L8 15 2 11V4.5Z M2 4.5 8 8l6-3.5 M8 8v7',
    interface: 'M8 1 15 8 8 15 1 8Z M6 8h4 M8 6v4',
    struct: 'M2 2h12v12H2Z M2 6h12 M6 6v8',
    union: 'M1 3h9v9H1Z M6 5h9v9H6Z',
    enum: 'M2 3h1m3 0h8 M2 8h1m3 0h8 M2 13h1m3 0h8',
    function: 'M11 2H9Q7 2 7 5L6 11Q6 14 4 14H3 M4 7h6',
    method: 'M5 3Q0 8 5 13 M11 3Q16 8 11 13 M7 8h2',
    field: 'M2 3h12v10H2Z M2 7h12 M6 7v6',
    property: 'M2 3h12v10H2Z M5 6h6 M5 10h3',
    constructor: 'M8 1 14 4.5V11L8 15 2 11V4.5Z M5 8h6 M8 5v6',
    file: 'M3 1h6l4 4v10H3Z M9 1v4h4 M6 8h4 M6 11h4'
}));

function markSymbol(link, kind) {
    const path = glyphs.get(kind);
    if (!path) return;
    const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    const shape = document.createElementNS(svg.namespaceURI, 'path');
    shape.setAttribute('d', path);
    svg.setAttribute('viewBox', '0 0 16 16');
    svg.setAttribute('aria-hidden', 'true');
    svg.append(shape);
    link.dataset.kind = kind;
    link.prepend(svg);
}

// The symbol list is available even before packed source files are loaded.
const definitions = new Map();
const paths = new Map();
function indexName(index, name, value) {
    if (!index.has(name)) index.set(name, []);
    index.get(name).push(value);
}
for (const file of groups.Files) {
    indexName(paths, file.name.split('/').pop(), file);
    for (const symbol of file.symbols)
        indexName(definitions, symbol.name.split('.').pop(), {file, symbol});
}

function sourceFiles(path, file) {
    const parts = file.name.split('/').slice(0, -1);
    for (const part of path.split('/')) {
        if (part === '..') parts.pop();
        else if (part !== '.') parts.push(part);
    }
    const localPath = parts.join('/');
    const name = parts.at(-1);
    const matches = (paths.get(name) || []).slice();
    if (!name.includes('.') || name.endsWith('.js')) {
        const base = name.replace(/\.js$/, '');
        for (const suffix of ['.ts', '.js', '.tsx', '.jsx'])
            if (base + suffix !== name) matches.push(...(paths.get(base + suffix) || []));
    }
    const local = matches.filter(f => f.context === file.context && f.name === localPath);
    return local.length ? local : matches;
}

function sourceToken(word, kind, file, prefix) {
    if (kind === 'comment' || kind === 'number') return;
    let items;
    if (kind === 'string') {
        if (!/(?:\bfrom|\bimport|\binclude|\brequire\s*\(|\bimport\s*\()\s*$/.test(prefix)) return;
        items = sourceFiles(word.slice(1, -1), file).map(file => ({file}));
    } else {
        const access = /(?:\.|->|::)\s*$/.test(prefix);
        if (!access && (kind === 'keyword' || primitives.has(word))) return;
        items = definitions.get(word);
        if (!items) return;
        if (access) {
            const members = items.filter(item => memberKinds.has(item.symbol.kind));
            if (members.length) items = members;
        }
    }
    if (!items.length) return;
    const button = label('button', word);
    button.setAttribute('aria-haspopup', 'dialog');
    button.onclick = () => openActions(word, items, file);
    return button;
}

const actions = document.createElement('dialog');
actions.id = 'actions';
actions.setAttribute('aria-labelledby', 'action-title');
document.body.append(actions);
actions.onclick = event => {
    const link = event.target.closest('a');
    if (link) {
        actions.close();
        if (link.hash === location.hash) jump();
    } else if (event.target === actions) {
        const box = actions.getBoundingClientRect();
        if (event.clientX < box.left || event.clientX > box.right ||
            event.clientY < box.top || event.clientY > box.bottom) actions.close();
    }
};
actions.onclose = () => actions.replaceChildren();
addEventListener('hashchange', () => actions.close());

function openActions(word, items, from) {
    const close = label('button', 'Close');
    close.onclick = () => actions.close();
    const title = label('h2', word);
    title.id = 'action-title';
    actions.replaceChildren(close, title);
    const choices = [...items].sort((a, b) => Number(b.file === from) - Number(a.file === from));
    if (choices.length > 1) actions.append(label('p', 'Choose a matching declaration or file.'));
    for (const {file, symbol} of choices) {
        const path = file.context + ' / ' + file.name;
        if (!symbol) {
            actions.append(ref(path, file.id), ref('Open source', file.id + 'L1'));
            continue;
        }
        const item = document.createElement('details');
        const summary = label('summary', symbol.name);
        markSymbol(summary, symbol.kind);
        summary.append(label('small', path));
        item.append(summary);
        actions.append(item);
        item.ontoggle = async () => {
            if (!item.open) return;
            item.ontoggle = null;
            const section = document.getElementById(file.id);
            if (packed) {
                try {
                    await load(+section.dataset.part);
                } catch {
                    item.append(label('p', 'Cannot load declaration. Check the offline part files.'));
                    return;
                }
            }
            const article = document.getElementById(symbol.id);
            const signature = label('code', article.querySelector('code').textContent);
            highlight(signature, symbol.id);
            const links = document.createElement('div');
            const source = article.querySelector('a');
            links.append(ref('View documentation', symbol.id), ref('Go to definition', source.hash.slice(1)),
                ref('Open file', file.id));
            item.append(signature, links, symbolPanels(symbol, article, links));
        };
        item.open = choices.length === 1;
    }
    actions.showModal();
    actions.scrollTop = 0;
}

function group(name, entries, open = false, context = false) {
    const details = document.createElement('details');
    const summary = label('summary', name);
    summary.append(label('em', String(entries.length)));
    details.append(summary);
    const body = document.createElement('div');
    details.append(body);
    let offset = 0;
    function more() {
        for (const entry of entries.slice(offset, offset + 60)) {
            if (entry.items) {
                const child = group(entry.name, entry.items);
                child.firstChild.title = entry.context || entry.version;
                body.append(child);
                continue;
            }
            const link = label('a', !context && !entry.kind ? entry.name.split('/').pop() : entry.name);
            link.href = '#' + entry.id;
            const kind = entry.kind || 'file';
            markSymbol(link, kind);
            link.title = kind + ' · ' + entry.context + ' · ' + entry.name;
            if (entry.id === location.hash.slice(1)) link.setAttribute('aria-current', 'location');
            if (context && entry.kind) link.append(label('em', entry.context));
            body.append(link);
        }
        offset += 60;
        if (entries.length > offset) {
            const button = label('button', 'Show more');
            button.onclick = () => { button.remove(); more(); };
            body.append(button);
        }
    }
    details.ontoggle = () => { if (details.open && !offset) more(); };
    if (open) { details.open = true; more(); }
    return details;
}

function filter() {
    const query = input.value.toLowerCase().trim();
    list.replaceChildren();
    local.hidden = !!query;
    for (const [name, entries] of Object.entries(groups)) {
        const hits = query ? entries.filter(e => e.name.toLowerCase().includes(query)) : entries;
        if (!hits.length) continue;
        list.append(group(name, hits, !!query || name === 'Packages', true));
    }
    if (!list.childElementCount) list.append(label('p', 'No matches'));
}
input.oninput = filter;
filter();

// Local script tags also work under file://, where fetch is usually unavailable.
const parts = new Map();
async function unpack(encoded) {
    const bytes = Uint8Array.from(atob(encoded), c => c.charCodeAt(0));
    const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
    return new Response(stream).text();
}

function cfdocPart(id, encoded) {
    parts.get(id).resolve(unpack(encoded).then(text => {
        const template = document.createElement('template');
        template.innerHTML = text;
        for (const section of template.content.children) {
            document.getElementById(section.id).replaceChildren(...section.childNodes);
        }
    }));
}

// Embedded modules share names and kinds with the navigation index.
// Signature and comment ranges are relative to the declaration's source line.
function restoreModule([id, language, records, text]) {
    const section = document.getElementById(id);
    const file = bySection.get(section);
    section.append(label('small', language), label('h2', file.context + ' / ' + file.name));
    const lines = [0];
    for (let i = text.indexOf('\n'); i >= 0; i = text.indexOf('\n', i + 1)) lines.push(i + 1);
    records.forEach(([line, signature, comment], i) => {
        function value(span) {
            if (typeof span === 'string') return span;
            const start = lines[line - 1] + span[0];
            return text.slice(start, start + span[1]);
        }
        const symbol = file.symbols[i];
        const article = document.createElement('article');
        article.id = symbol.id;
        article.append(ref('L' + line + ' ↗', id + 'L' + line), label('em', symbol.kind), ' ',
            label('strong', symbol.name), label('code', value(signature)));
        if (symbol.kind === 'section' && comment?.pod) {
            // The packer retains only the escaped markup emitted by CFDoc.
            article.insertAdjacentHTML('beforeend', comment.pod);
        } else if (comment) article.append(label('p', value(comment)));
        section.append(article);
    });
    const details = document.createElement('details');
    const pre = label('pre', text);
    pre.dataset.raw = '';
    details.append(label('summary', 'Source code'), pre);
    section.append(details);
}

function load(id) {
    if (typeof inlineParts !== 'undefined' && !parts.has(id)) {
        const ready = unpack(inlineParts[id]).then(raw => JSON.parse(raw).forEach(restoreModule));
        parts.set(id, {ready});
    }
    if (!parts.has(id)) {
        const part = {};
        part.ready = new Promise((resolve, reject) => {
            part.resolve = resolve;
            const script = document.createElement('script');
            script.src = 'part-' + id + '.js';
            script.onerror = reject;
            document.head.append(script);
        });
        parts.set(id, part);
    }
    return parts.get(id).ready;
}

function numberLines(details) {
    const pre = details.querySelector('pre[data-raw]');
    if (!pre) return;
    const lines = pre.textContent.split('\n');
    if (!lines.at(-1)) lines.pop();
    pre.removeAttribute('data-raw');
    pre.textContent = '';
    lines.forEach((line, i) => {
        const span = document.createElement('span'), a = document.createElement('a');
        span.id = details.parentNode.id + 'L' + (i + 1);
        a.href = '#' + span.id;
        a.textContent = i + 1;
        span.append(a, line);
        pre.append(span);
    });
}
document.addEventListener('toggle', e => {
    if (e.target.open && e.target.matches('section > details')) {
        numberLines(e.target);
        colorSource(e.target);
    }
}, true);

let active = null;
let revision = 0;
if (compact) sections.forEach(s => s.hidden = true);

async function show(section, line) {
    const request = ++revision;
    if (compact && active) active.hidden = true;
    active = section;
    statusLine.hidden = !!section;
    statusLine.textContent = 'No matches';
    if (!section) return;
    if (packed) {
        try {
            if (!window.DecompressionStream) throw Error();
            await load(+section.dataset.part);
        } catch {
            if (request !== revision) return;
            statusLine.hidden = false;
            statusLine.textContent = 'Cannot open module. Keep the part files beside the index and use a browser with gzip support.';
            return;
        }
        if (request !== revision) return;
    }
    const file = bySection.get(section);
    const type = line && classFor(file, line);
    document.body.classList.toggle('reading', !!type);
    for (const link of browse.querySelectorAll('[aria-current]')) link.removeAttribute('aria-current');
    const current = line || file.id;
    for (const link of browse.querySelectorAll('a[href="#' + current + '"]')) link.setAttribute('aria-current', 'page');
    if (type) {
        readClass(file, type, line);
        return;
    }
    browse.append(local);
    reader.hidden = true;
    section.hidden = false;
    for (const code of section.querySelectorAll('article > code')) highlight(code);
    for (const entry of file.symbols) {
        const article = document.getElementById(entry.id);
        if (entry.kind === 'function') {
            if (!article.querySelector('.inline-panel')) {
                const controls = sourceActions(article.querySelector('a'));
                article.append(symbolPanels(entry, article, controls));
            }
            continue;
        }
        if (!typeKinds.has(entry.kind) && !memberKinds.has(entry.kind)) continue;
        const strong = article.querySelector('strong');
        if (!strong.firstElementChild) strong.replaceChildren(ref(entry.name, entry.id));
    }
    if (!compact && !line && location.hash === '#' + file.id) section.scrollIntoView();
    if (local.dataset.file !== section.id) {
        local.dataset.file = section.id;
        if (file.symbols.length) local.replaceChildren(group('On this page', file.symbols, true));
        else local.replaceChildren();
    }
    if (line && line.includes('S')) {
        document.getElementById(line)?.scrollIntoView({block: 'start'});
    } else if (line) {
        const details = section.querySelector(':scope > details');
        numberLines(details);
        colorSource(details);
        details.open = true;
        document.getElementById(line)?.scrollIntoView({block: 'center'});
    } else if (compact) window.scrollTo(0, 0);
}

function jump() {
    expandNav(false);
    const id = location.hash.slice(1);
    const match = /^(m[0-9]+)([LS][0-9]+)?$/.exec(id);
    const section = match && document.getElementById(match[1]);
    show(section || home, section && match[2] && id);
}
document.querySelector('nav').onclick = e => {
    const link = e.target.closest('a');
    if (link) {
        expandNav(false);
        if (link.hash === location.hash) jump();
    }
};
addEventListener('hashchange', jump);
jump();

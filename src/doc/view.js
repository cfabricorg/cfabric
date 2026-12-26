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
    Enums: [], Functions: [], Methods: [], Properties: [], Files: []
};
const categories = {class: 'Classes', interface: 'Interfaces', struct: 'Structs',
    union: 'Unions', enum: 'Enums', function: 'Functions', method: 'Methods', property: 'Properties'};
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
        if (packed) {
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
            const link = label('a', entry.name);
            link.href = '#' + entry.id;
            link.title = entry.context + ' · ' + entry.name;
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
function cfdocPart(id, encoded) {
    const bytes = Uint8Array.from(atob(encoded), c => c.charCodeAt(0));
    const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
    parts.get(id).resolve(new Response(stream).text().then(text => {
        const template = document.createElement('template');
        template.innerHTML = text;
        for (const section of template.content.children) {
            document.getElementById(section.id).replaceChildren(...section.childNodes);
        }
    }));
}

function load(id) {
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
    if (e.target.open && e.target.closest('main')) {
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
    const current = type ? type.id : (line || file.id);
    for (const link of browse.querySelectorAll('a[href="#' + current + '"]')) link.setAttribute('aria-current', 'page');
    if (type) {
        readClass(file, type, line);
        return;
    }
    reader.hidden = true;
    section.hidden = false;
    for (const code of section.querySelectorAll('article code')) highlight(code);
    for (const entry of file.symbols) {
        if (entry.kind !== 'class' && entry.kind !== 'interface') continue;
        const strong = document.getElementById(entry.id).querySelector('strong');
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
        const details = section.querySelector('details');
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

const input = document.querySelector('input');
const sections = [...document.querySelectorAll('section')];
const files = [...document.querySelectorAll('.file')];
const packed = sections[0]?.hasAttribute('data-part');
const compact = packed || !!document.querySelector('pre[data-raw]');
const statusLine = document.getElementById('empty');
const index = sections.map((s, i) => (files[i].textContent + ' ' +
    (packed ? s.dataset.names : s.textContent)).toLowerCase());
const publicHeader = 'include/' + document.querySelector('h1').textContent + '.h';
const home = sections[files.findIndex(a => a.textContent === publicHeader)] || sections[0];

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
    if (e.target.open) numberLines(e.target);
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
    section.hidden = false;
    if (line) {
        const details = section.querySelector('details');
        numberLines(details);
        details.open = true;
        document.getElementById(line)?.scrollIntoView({block: 'center'});
    } else if (compact) window.scrollTo(0, 0);
}

input.oninput = () => {
    const query = input.value.trim().toLowerCase();
    let first = null;
    sections.forEach((s, i) => {
        const hit = index[i].includes(query);
        files[i].hidden = !hit;
        if (hit && !first) first = s;
        if (!compact) s.hidden = !hit;
    });
    show(query ? first : home);
};

function jump() {
    const id = location.hash.slice(1);
    const match = /^(m[0-9]+)(L[0-9]+)?$/.exec(id);
    const section = match && document.getElementById(match[1]);
    show(section || home, section && match[2] && id);
}
document.querySelector('nav').onclick = e => {
    if (e.target.hash === location.hash) jump();
};
addEventListener('hashchange', jump);
jump();

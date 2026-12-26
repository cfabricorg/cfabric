// Highlight text nodes only. Source text and comments never become HTML.
const tokens = /\/\/.*|\/\*[\s\S]*?\*\/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|`(?:\\.|[^`\\])*`|[A-Za-z_$][\w$]*|\b\d+(?:\.\d+)?\b/g;
const keywords = new Set(('abstract async await break case catch class const constructor continue declare def default do else enum export extends extern false for from function get if implements import in interface let namespace new null override private protected public readonly return set static struct super switch this throw true try type typedef undefined union var virtual while').split(' '));
const primitives = new Set('any bigint bool boolean char double float int long never number object short signed size_t string unknown unsigned void'.split(' '));

function highlight(node, self, nearby, member) {
    if (node.dataset.colored) return;
    const text = node.textContent;
    const fragment = document.createDocumentFragment();
    let pos = 0;
    for (const match of text.matchAll(tokens)) {
        const word = match[0];
        const kind = word === member ? 'member' : word.startsWith('/') ? 'comment' : /^["'`]/.test(word) ? 'string'
            : keywords.has(word) ? 'keyword' : /^\d/.test(word) ? 'number'
            : primitives.has(word) || /^[A-Z]|^u?int(8|16|32|64)_t$/.test(word) ? 'type'
            : /^\??\s*\(/.test(text.slice(match.index + word.length, match.index + word.length + 12)) ? 'call' : '';
        if (!kind) continue;
        const destination = kind === 'type' && node.tagName === 'CODE' && (nearby?.get(word) || typeLinks.get(word));
        const token = destination && destination !== self ? ref(word, destination) : document.createElement('span');
        token.className = 'tok-' + kind;
        token.textContent = word;
        fragment.append(text.slice(pos, match.index), token);
        pos = match.index + word.length;
    }
    fragment.append(text.slice(pos));
    node.replaceChildren(fragment);
    node.dataset.colored = '1';
}

function colorSource(details) {
    for (const line of details.querySelectorAll('pre > span')) {
        if (line.dataset.colored) continue;
        const anchor = line.firstElementChild;
        anchor.remove();
        highlight(line);
        line.prepend(anchor);
    }
}

const typeKinds = new Set(['class', 'interface', 'struct', 'union']);
const memberKinds = new Set(['field', 'method', 'property']);

function classFor(file, id) {
    const entry = file.symbols.find(s => s.id === id);
    if (!entry) return null;
    if (typeKinds.has(entry.kind)) return entry;
    if (!memberKinds.has(entry.kind)) return null;
    const owner = entry.name.split('.')[0];
    return file.symbols.find(s => s.name === owner && typeKinds.has(s.kind));
}

function ref(text, id) {
    const link = label('a', text);
    link.href = '#' + id;
    return link;
}

function readClass(file, type, target) {
    const declaration = document.getElementById(type.id);
    const heading = document.createElement('div');
    heading.className = 'class-heading';
    const crumb = label('div', file.context + '  /  ');
    crumb.className = 'crumb';
    crumb.append(ref(file.name, file.id));
    const title = label('h1', type.name);
    markSymbol(title, type.kind);
    const line = declaration.querySelector('a').cloneNode(true);
    line.textContent = 'Source · ' + line.textContent;
    line.className = 'source-link';
    const code = label('code', declaration.querySelector('code').textContent);
    // Resolve local types even when other packages reuse the same name.
    const nearby = new Map();
    for (const s of file.symbols) {
        if (typeKinds.has(s.kind) || s.kind === 'enum')
            nearby.set(s.name, nearby.has(s.name) ? null : s.id);
    }
    highlight(code, type.id, nearby);
    heading.append(crumb, line, label('small', type.kind), title, code);
    const intro = declaration.querySelector('p');
    if (intro) heading.append(intro.cloneNode(true));

    const buckets = new Map(['Constructor', 'Fields', 'Properties', 'Static methods', 'Methods', 'Private', 'Protected']
        .map(name => [name, []]));
    const members = file.symbols.filter(s => memberKinds.has(s.kind) && s.name.startsWith(type.name + '.'));
    for (const s of members) {
        const article = document.getElementById(s.id);
        const sig = article.querySelector('code').textContent;
        const name = s.name.slice(type.name.length + 1);
        const constructor = s.kind === 'method' && (name === 'constructor' || name === '__init__' ||
            name === type.name || name.startsWith(type.name + '.'));
        const category = constructor ? 'Constructor' : s.kind === 'field' ? 'Fields'
            : s.kind === 'property' ? 'Properties' : /^private\b/.test(sig) ? 'Private'
            : /^protected\b/.test(sig) ? 'Protected' : /^(?:(?:public|async)\s+)*static\b/.test(sig) ? 'Static methods' : 'Methods';
        buckets.get(category).push({s, article, sig, name});
    }
    const bar = document.createElement('div');
    bar.className = 'member-bar';
    const search = document.createElement('input');
    search.type = 'search';
    search.placeholder = 'Filter members';
    search.setAttribute('aria-label', search.placeholder);
    const body = document.createElement('div');
    body.className = 'members';
    const tabs = new Map();
    const rows = [];
    const categories = new Map();
    function tab(name, count) {
        const button = label('button', name);
        button.append(label('em', String(count)));
        button.onclick = () => select(name);
        tabs.set(name, button);
        bar.append(button);
    }
    const outline = ref(type.name, type.id);
    markSymbol(outline, type.kind);
    local.replaceChildren(outline);
    browse.prepend(local);
    const multiple = [...buckets.values()].filter(items => items.length).length > 1;
    if (multiple) tab('All', members.length);
    let focus = 'All';
    for (const [category, items] of buckets) {
        if (!items.length) continue;
        if (multiple) tab(category, items.length);
        const links = items.map(({s, sig, name}) => {
            const optional = sig.replace(/^(?:(?:public|private|protected|readonly|static|abstract|async)\s+)*/, '').startsWith(name + '?');
            return {...s, name: optional ? name + '?' : name, kind: category === 'Constructor' ? 'constructor' : s.kind};
        });
        local.append(group(category, links, true));
        const block = document.createElement('div');
        const h = label('h2', multiple ? category : category + ' (' + items.length + ')');
        block.append(h);
        categories.set(category, block);
        for (const {s, article, sig, name} of items) {
            const row = document.createElement('div');
            row.className = 'member';
            const anchor = ref('#', s.id);
            anchor.title = 'Link to ' + name;
            anchor.setAttribute('aria-label', anchor.title);
            const source = article.querySelector('a').cloneNode(true);
            source.title = 'View source for ' + name;
            const signature = label('code', sig.replace(/\n  /g, '\n'));
            highlight(signature, type.id, nearby, name.split('.').pop());
            row.append(anchor, signature, source);
            const comment = article.querySelector('p');
            if (comment) row.append(comment.cloneNode(true));
            rows.push({row, category, entry: s, text: (sig + ' ' + (comment?.textContent || '')).toLowerCase()});
            block.append(row);
        }
        body.append(block);
    }
    if (multiple) bar.append(search);
    else if (members.length) bar.append(body.querySelector('h2'), search);
    const empty = label('p', 'No matching members');
    body.append(empty);
    function select(name) {
        focus = name;
        const query = search.value.toLowerCase().trim();
        for (const [key, button] of tabs) button.setAttribute('aria-pressed', String(key === name));
        for (const {row, category, text} of rows) {
            row.hidden = (name !== 'All' && name !== category) || !text.includes(query);
        }
        for (const block of categories.values()) block.hidden = !block.querySelector('.member:not([hidden])');
        empty.hidden = rows.some(item => !item.row.hidden);
        if (members.length && bar.getBoundingClientRect().top <= 0) body.scrollIntoView();
    }
    search.oninput = () => select(focus);
    reader.replaceChildren(heading);
    if (members.length) reader.append(bar, body);
    else reader.append(label('p', 'No members indexed for this declaration. Open the source to inspect it.'));
    reader.hidden = false;
    window.scrollTo(0, 0);
    select('All');
    const selected = rows.find(item => item.entry.id === target);
    if (selected) {
        selected.row.classList.add('selected');
        // Keep the declaration visible when the linked member already fits.
        if (selected.row.getBoundingClientRect().bottom > window.innerHeight)
            selected.row.scrollIntoView({block: 'center'});
    }
    local.dataset.file = '';
}

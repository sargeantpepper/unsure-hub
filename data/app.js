function setText(id, value) {
    document.getElementById(id).textContent = value ?? '-';
}

function setConnection(ok, text) {
    document.getElementById('connection').className = 'badge ' + (ok ? 'on' : 'off');
    setText('connection-text', text);
}

const MQTT_TEXT = {
    connected: 'MQTT connected',
    disconnected: 'MQTT disconnected',
    not_configured: 'MQTT not configured'
};

function flapClockText(clock, records) {
    if (clock.synced_at) return `synchronised at ${clock.synced_at}`;
    if (clock.key_proven) return 'synchronisation pending';
    // such a flap does not send the reports the key of its clock is learnt from
    if (records) return 'not set by the hub for a flap using records';
    return 'waiting for enough hourly clock reports (up to 9 hours)';
}

function commandKeyText(key) {
    if (!key) return 'none: needed by some flaps, see Listening mode';
    if (key.ready) return `ready (session ${key.session})`;
    return `of session ${key.session}, which the flap has left: capture it again`;
}

// Buttons telling where a pet is, when it did not use the flap.
function positionForm(pet) {
    const button = (name, label) => element('button', {type: 'submit', name, value: pet.slot,
        className: 'btn btn-light btn-small' + (pet.location === name ? ' active' : '')}, label);
    return element('form', {method: 'POST', action: '/location'},
        button('inside', 'Inside'), button('outside', 'Outside'));
}

const ACCESS_NAMES = ['Unlocked', 'Indoor only', 'Keep Out', 'Locked'];

// The list changing what a flap using records lets a pet do, showing its current access.
function accessForm(pet, ready) {
    const known = pet.access !== null;
    const select = element('select', {name: 'access', required: true, disabled: !known || !ready},
        ...ACCESS_NAMES.map(name => element('option', {selected: pet.access === name}, name)));
    const button = element('button', {type: 'submit', name: 'pet', value: pet.slot, disabled: !known || !ready,
        className: 'btn btn-light btn-small'}, 'Set');
    button.dataset.pet = pet.name;
    const remove = element('button', {type: 'submit', name: 'remove', value: pet.slot, disabled: !known || !ready,
        className: 'btn btn-light btn-small', title: 'Remove the chip from the memory of the flap'}, 'Remove');
    remove.dataset.pet = pet.name;
    return element('form', {method: 'POST', action: '/command',
        title: known ? '' : 'The flap has not told where it keeps this chip'}, select, button, remove);
}

// The name of a pet, in a field changing it.
function nameForm(pet) {
    const button = element('button', {type: 'submit', className: 'btn btn-light btn-small'}, 'Save');
    button.dataset.pet = pet.name;
    return element('form', {method: 'POST', action: '/pets'},
        element('input', {type: 'hidden', name: 'slot', value: pet.slot}),
        element('input', {name: 'name', defaultValue: pet.name, maxLength: 31,
            title: 'Name of the pet; save it empty to forget the pet'}),
        button);
}

function petRow(pet, key) {
    const cell = (...content) => element('td', {}, ...content);
    const name = cell(nameForm(pet));
    if (pet.chip) name.append(element('div', {className: 'muted chip'}, `chip ${pet.chip}`));
    const row = element('tr', {}, name, cell(pet.location), cell(positionForm(pet)));
    if (key) row.append(cell(element('strong', {}, pet.access ?? 'unknown')), cell(accessForm(pet, key.ready)));
    return row;
}

// One row per pet: its position and, for a flap using records, its access, each followed
// by the controls changing it.
function petTable(pets, key) {
    const title = (text, colSpan = 1) => element('th', {colSpan}, text);
    const titles = element('tr', {}, title('Pet'), title('Position', 2));
    if (key) titles.append(title('Access', 2));
    return element('table', {className: 'pets'}, element('thead', {}, titles),
        element('tbody', {}, ...pets.map(pet => petRow(pet, key))));
}

let shownPets = '';

// Rebuilt only on a change, so that a button is not replaced while being pressed.
function showPets(s) {
    const list = document.getElementById('pets');
    setText('pets-summary', s.pets.length ? `· ${s.pets.length} pet${s.pets.length === 1 ? '' : 's'}` : '');
    const content = JSON.stringify([s.pets, s.command_key]);
    if (content === shownPets || list.contains(document.activeElement)) return;
    shownPets = content;
    if (s.pets.length) list.replaceChildren(petTable(s.pets, s.command_key));
    else list.textContent = 'No pet yet: they show up once the flap tells about them';
}

let shownTimes;    // the curfew times last put in their fields

// The curfew and its windows: the first one, and three more for a flap using records.
function showCurfew(s, ready) {
    const {enabled, lock_at, unlock_at, flap} = s.curfew;
    const windows = [{lock_at, unlock_at}, ...(s.curfew.more || [])];
    // a window with the same time twice is never in: shown as empty
    const shown = windows.map(w => w && w.lock_at !== w.unlock_at ? w : null);
    const form = document.getElementById('curfew-controls');
    // only on a change, so that times not yet saved are kept
    if (shownTimes !== JSON.stringify(shown)) {
        shownTimes = JSON.stringify(shown);
        const names = [['lock_at', 'unlock_at'], ['w1l', 'w1u'], ['w2l', 'w2u'], ['w3l', 'w3u']];
        shown.forEach((w, i) => {
            form.elements[names[i][0]].value = w ? w.lock_at : '';
            form.elements[names[i][1]].value = w ? w.unlock_at : '';
        });
    }
    // the hub applies the windows of a flap using records, while the curfew is on: the table is
    // then only shown in that mode. Hidden, its fields are not sent. Another flap has one window,
    // which it needs.
    const hideTable = !!s.command_key && !enabled;
    document.getElementById('curfew-times').hidden = hideTable;
    document.getElementById('curfew-save').hidden = hideTable;
    document.querySelectorAll('#curfew-table input').forEach(input => { input.disabled = hideTable; });
    document.querySelectorAll('#curfew-table tr.more').forEach(row => { row.hidden = !s.command_key; });
    form.elements.lock_at.required = form.elements.unlock_at.required = !s.command_key;
    form.querySelector('tr .clear').hidden = !s.command_key;
    const button = document.getElementById('curfew-button');
    button.disabled = !ready && !enabled;
    button.value = enabled ? 'off' : 'on';
    button.textContent = enabled ? 'Disable curfew and unlock' : 'Enable curfew';
    button.classList.toggle('active', enabled);
    setText('curfew-state', enabled ? 'on' : 'off');
    const used = shown.filter(Boolean).length;
    setText('curfew-summary', s.command_key
        ? `· ${enabled ? 'on' : 'off'}, ${used} window${used === 1 ? '' : 's'}`
        : `· ${enabled ? 'on' : 'off'}`);
    // a flap using records is kept in by the hub; another one keeps its own curfew
    setText('curfew-note', s.command_key
        ? (enabled
            ? 'The hub keeps the flap in during these windows and unlocks it otherwise. An empty window is not used.'
            : `Enable the curfew to see and set its windows (${used} in use): the hub then keeps the flap in during them and unlocks it otherwise.`)
        : `The flap keeps its own curfew: saving writes these times into it${
            flap ? ` (it has ${flap.lock_at} to ${flap.unlock_at})` : ''}.`);
    document.getElementById('curfew-note').hidden = false;
}

document.getElementById('curfew-table').addEventListener('click', event => {
    if (!event.target.classList.contains('clear')) return;
    event.target.closest('tr').querySelectorAll('input').forEach(input => { input.value = ''; });
});

let shownLock;    // the mode of the flap last put in the lock list

// The lock mode, and the list changing it.
function showLock(s, ready) {
    // during the curfew of the hub, the mode the flap is in too
    setText('lock-mode', s.lock_mode === s.flap_mode ? s.lock_mode : `${s.lock_mode} (${s.flap_mode})`);
    const form = document.getElementById('lock-controls');
    const list = form.elements.lock;
    // only on a change, so that a choice not yet sent is kept
    if (s.flap_mode !== shownLock) {
        shownLock = s.flap_mode;
        list.value = shownLock;
    }
    list.disabled = !ready;
    form.querySelector('button').disabled = !ready;
}

// The session of the flap, and the state of its register key where one is expected.
function sessionText(session, records) {
    if (!session) return 'waiting for the flap';
    const state = session.verified ? 'key verified' : records ? '' : 'key not verified yet';
    return [`${session.id}${state ? ' - ' + state : ''}`, `key ${session.key}`].join(', ');
}

// A flap using records only takes commands while the key of its session is known.
function showControls(s) {
    const ready = !s.command_key || s.command_key.ready;
    showLock(s, ready);
    showCurfew(s, ready);
    document.getElementById('access-note').hidden = !s.command_key;
    // only a flap using records tells its chips
    document.getElementById('chip-controls').hidden = !s.command_key;
    const reading = s.chip_reading === 'reading';
    document.getElementById('chips-button').disabled = !s.command_key?.ready || reading;
    setText('chips-state', reading ? 'reading, a few minutes' : s.chip_reading ?? 'read when the flap connects');
    document.getElementById('time-controls').hidden = !s.command_key;
    document.getElementById('clock-title').hidden = !s.command_key;
    document.getElementById('time-button').disabled = !s.command_key?.ready;
    document.getElementById('time-offset').disabled = !s.command_key?.ready;
    setText('time-state', s.time_set ?? 'sends what the other hub sends: UTC, no time zone');
    document.getElementById('curfew-clear-controls').hidden = !s.command_key;
    document.getElementById('curfew-clear-button').disabled = !s.command_key?.ready;
    const clock = s.record_clock;
    document.getElementById('clock-state').hidden = !clock;
    if (clock) {
        // a report reaches the hub a few seconds after the flap writes it: the flap then seems behind
        const late = -clock.offset_s;
        setText('clock-state', `Clock of the flap, in its latest report: ${clock.utc} UTC, `
            + (late >= 0 ? `${late} s before the hub heard it` : `${-late} s after the hub heard it`));
    }
}

function element(tag, attributes, ...children) {
    const node = Object.assign(document.createElement(tag), attributes);
    node.append(...children);
    return node;
}

// A chip that no pet has: a new one read from the flap, or that of a forgotten pet. Naming
// it adds the pet.
function chipRow(chip, label) {
    return element('form', {method: 'POST', action: '/pets', className: 'new-chip'},
        element('span', {}, `${label} ${chip}`),
        element('input', {type: 'hidden', name: 'chip', value: chip}),
        element('input', {name: 'name', placeholder: 'Pet name', required: true, maxLength: 31}),
        element('button', {type: 'submit', className: 'btn btn-light btn-small'}, 'Add this pet'));
}

const shownChips = {};

// Rebuilt only on a change, and never while a name is being typed.
function showChips(id, chips, label) {
    const list = document.getElementById(id);
    const content = JSON.stringify(chips);
    if (content === shownChips[id] || list.contains(document.activeElement)) return;
    shownChips[id] = content;
    list.replaceChildren(...chips.map(chip => chipRow(chip, label)));
}

// A passage of the flap, with a list telling its direction where the hub cannot read it.
function passageRow(passage) {
    const who = passage.pet ?? 'Unknown chip';
    const record = passage.record > 1 ? `, record ${passage.record}` : '';
    const direction = {in: 'came in', out: 'went out'}[passage.direction]
        ?? passage.direction ?? 'direction unknown';
    const row = element('div', {className: 'passage'},
        element('p', {},
            element('strong', {}, `${passage.time ?? '--:--:--'} ${who}`),
            ` - ${direction} `,
            element('span', {className: 'muted'},
                `(chip ${passage.chip_number ?? passage.chip}, code ${passage.code}${record})`)));
    // the direction bytes of other records mean nothing: only those of a pet calibrate them
    if (passage.slot && !passage.direction) {
        const option = (value, label) => element('option', {value}, label);
        row.append(element('form', {method: 'POST', action: '/passage'},
            element('input', {type: 'hidden', name: 'id', value: passage.id}),
            element('select', {name: 'action', required: true, ariaLabel: 'What the pet did'},
                element('option', {value: '', selected: true, disabled: true}, 'What did it do?'),
                option('out', 'It went out'), option('in', 'It came in'),
                option('not-out', 'It did not go out'), option('not-in', 'It did not come in')),
            element('button', {type: 'submit', className: 'btn btn-light btn-small'}, 'Set')));
    }
    return row;
}

function showCalibration(calibration) {
    const lines = calibration.directions.map(d => `Record ${d.record}: going out ${d.out}, coming in ${d.in}`);
    if (lines.length) lines.unshift(`Flap session ${calibration.session}`);
    if (calibration.readable.length) {
        lines.unshift(`Chip numbers readable (session ${calibration.key_session}): `
            + `record ${calibration.readable.join(' and ')}`);
    }
    document.getElementById('calibration').replaceChildren(
        ...(lines.length ? lines : ['Nothing yet']).map(text => element('div', {}, text)));
}

let shownPassages = '';

// Rebuilt only on a change, and never while a direction is being told.
function showPassages(s) {
    const list = document.getElementById('passages');
    const content = JSON.stringify(s.passages);
    const chosen = [...list.querySelectorAll('select')].some(select => select.value);
    if (content === shownPassages || chosen || list.contains(document.activeElement)) return;
    shownPassages = content;
    if (s.passages.length) list.replaceChildren(...s.passages.map(passageRow));
    else list.textContent = 'Nothing since the hub started';
}

let listening = false;
let soon;    // the next refresh while a command is on its way

// One button posting a single field to /listen.
function listenButton(name, value, label, title) {
    return element('form', {method: 'POST', action: '/listen'},
        element('input', {type: 'hidden', name, value}),
        element('button', {type: 'submit', className: 'btn btn-light btn-small', title}, label));
}

let shownHeard = '';

// The radio address of this hub, and the addresses heard while listening.
function showHeard(s) {
    setText('hub-address', s.hub_address);
    setText('hub-address-note', s.hub_address_default ? '(built from the MAC of this chip)' : '(taken from another hub)');
    const reset = document.getElementById('hub-address-reset');
    reset.replaceChildren(...(s.hub_address_default ? [] : [listenButton('use', 'default', 'Build it again',
        'Back to the address built from the MAC of this chip')]));
    const content = JSON.stringify([s.heard, s.listen_filter, s.hub_address]);
    const list = document.getElementById('heard');
    if (content === shownHeard || list.contains(document.activeElement)) return;
    shownHeard = content;
    document.getElementById('listen-filter').hidden = !s.heard.some(p => p.role === 'hub');
    const filter = document.getElementById('listen-filter-list');
    filter.replaceChildren(element('option', {value: 'all', selected: !s.listen_filter}, 'all the hubs'),
        ...s.heard.filter(p => p.role === 'hub').map(p =>
            element('option', {value: p.address, selected: p.address === s.listen_filter}, p.address)));
    if (!s.heard.length) {
        list.textContent = s.listening ? 'Nothing heard yet' : 'Start listening to see the addresses heard';
        return;
    }
    const title = text => element('th', {}, text);
    const rows = s.heard.map(p => {
        const mine = p.address === s.hub_address;
        const actions = element('td', {});
        if (p.role === 'hub') {
            actions.append(listenButton('filter', p.address, 'Filter', 'Show only the frames of this hub'));
            if (!mine) actions.append(listenButton('use', p.address, 'Use this address',
                'Take this address, to take its flap over without pairing it'));
        }
        const row = element('tr', {}, element('td', {}, element('code', {}, p.address)),
            element('td', {}, mine ? `${p.role} (this hub)` : p.role), element('td', {}, String(p.frames)),
            element('td', {}, new Date(p.last * 1000).toLocaleTimeString()), actions);
        return row;
    });
    list.replaceChildren(element('table', {className: 'pets', id: 'heard-table'},
        element('thead', {}, element('tr', {}, title('Address'), title('Seen as'), title('Frames'), title('Last'), title(''))),
        element('tbody', {}, ...rows)));
}

let shownCapture = '';

// A command of a hub, the report of the flap answering it, or its acknowledgement, frozen by
// an armed capture.
function showCapture(s) {
    const c = s.capture;
    const armButton = document.getElementById('capture-arm-button');
    const clearButton = document.getElementById('capture-clear-button');
    const solveButton = document.getElementById('capture-solve-button');
    armButton.disabled = !s.listening || c.armed;
    clearButton.disabled = !c.frames.length && !c.armed;
    // solving does not need the capture to be done: once a command, its report and its
    // acknowledgement are among the frames, it works whether or not more keep arriving
    solveButton.disabled = c.frames.length < 3;
    setText('capture-state', !s.listening ? 'off, start listening first'
        : c.armed ? `armed, ${c.frames.length} kept (3 needed to solve)` : c.frames.length ? 'done' : 'off');
    const solved = document.getElementById('capture-solved');
    solved.hidden = !c.solved;
    solved.textContent = c.solved ?? '';
    const content = JSON.stringify(c);
    const list = document.getElementById('capture-frames');
    if (content === shownCapture || list.contains(document.activeElement)) return;
    shownCapture = content;
    if (!c.frames.length) {
        list.textContent = c.armed ? 'Waiting for a command, its report and its acknowledgement…' : '';
        return;
    }
    const title = text => element('th', {}, text);
    const rows = c.frames.map(f => element('tr', {},
        element('td', {}, f.tag), element('td', {}, String(f.len)), element('td', {}, element('code', {}, f.hex))));
    list.replaceChildren(element('table', {className: 'pets'},
        element('thead', {}, element('tr', {}, title('Frame'), title('Bytes'), title('Hex'))),
        element('tbody', {}, ...rows)));
}

function showListening(s) {
    const on = s.listening;
    const button = document.getElementById('listen-button');
    setText('listen-state', on ? 'listening, nothing is sent to the flap' : 'off, this hub answers the flap');
    setText('debug-summary', on ? '· listening' : '');
    button.value = on ? 'off' : 'on';
    button.textContent = on ? 'Stop listening' : 'Start listening';
    button.disabled = false;
    // the log is the point of this mode: open it once, when the mode is first seen
    if (on && !listening) document.getElementById('debug').open = true;
    listening = on;
    showHeard(s);
    showCapture(s);
}

function showStatus(s) {
    setConnection(s.mqtt === 'connected', MQTT_TEXT[s.mqtt]);
    showListening(s);
    setText('firmware', s.firmware);
    setText('time', s.time ?? 'waiting for NTP');
    setText('session', sessionText(s.session, s.command_key));
    setText('flap-clock', flapClockText(s.flap_clock, s.command_key));
    setText('command-key', commandKeyText(s.command_key));
    setText('key-search', s.key_search || '-');
    setText('command-status', s.command_status);
    setText('battery', s.battery ? `${s.battery.volts.toFixed(2)} V (${s.battery.pct} %)` : 'waiting');
    setText('last-event', s.last_event);
    showPets(s);
    showControls(s);
    // a command is confirmed within seconds
    clearTimeout(soon);
    if (s.command_status.startsWith('sending')) soon = setTimeout(refreshStatus, 3000);
    showChips('new-chips', s.new_chips, 'New chip');
    showChips('ignored-list', s.ignored_chips, 'Chip');
    document.getElementById('ignored-chips').hidden = !s.ignored_chips.length;
    showPassages(s);
    showCalibration(s.calibration);
}

async function refreshStatus() {
    try {
        const response = await fetch('/api/status', {cache: 'no-store'});
        if (!response.ok) throw new Error(response.status);
        showStatus(await response.json());
    } catch (e) {
        setConnection(false, 'Hub unreachable');
    }
}

function radioText(r) {
    if (!r.started) return 'Radio not started yet (about 10 s after the Wi-Fi connection)';
    const signal = r.frames ? `, last signal ${r.last_rssi} dBm` : '';
    return `Channel ${r.channel} - received ${r.frames} (dropped ${r.dropped})${signal} - `
        + `sent ${r.tx_done} (failed ${r.tx_failed})`;
}

function logLine(line) {
    const count = line.count > 1 ? ` (x${line.count})` : '';
    return `${line.time ?? '--:--:--'}  ${line.text}${count}`;
}

// The hub only holds its latest lines: the page keeps all those it receives.
const MAX_LINES = 5000;
const kept = new Map();    // oldest first, by boot of the hub and line number
let lastBoot = null, nextLine = 0;

function keepLines(log) {
    const note = text => kept.set(`note:${log.boot}:${log.first}`, {text: `---- ${text} ----`, count: 1});
    if (log.boot !== lastBoot) {
        if (lastBoot !== null) note('hub restarted');
        lastBoot = log.boot;
    } else if (log.first > nextLine) {
        note(`${log.first - nextLine} lines missed`);
    }
    // a line already received is updated in place: its count may have grown
    log.lines.forEach((line, i) => kept.set(`${log.boot}:${log.first + i}`, line));
    nextLine = log.first + log.lines.length;
    for (const key of kept.keys()) {
        if (kept.size <= MAX_LINES) break;
        kept.delete(key);
    }
}

const keptLines = () => Array.from(kept.values(), logLine);

function saveLog() {
    const file = new Blob([keptLines().join('\n') + '\n'], {type: 'text/plain'});
    const link = element('a', {href: URL.createObjectURL(file), download: 'unsure-hub-log.txt'});
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 10000);    // after the download started
}

const debug = document.getElementById('debug');
let clearings = 0;    // a log requested before the latest clearing is out of date

function showLog() {
    setText('log', keptLines().reverse().join('\n') || 'Nothing yet');
}

// Only fetched while the log is open or the hub is listening; newest line first.
async function refreshLog() {
    if (!debug.open && !listening) return;
    const asked = clearings;
    try {
        const response = await fetch('/api/log', {cache: 'no-store'});
        if (!response.ok) throw new Error(response.status);
        const log = await response.json();
        if (asked !== clearings) return;
        // the time shows that the log is alive even when nothing new arrives
        setText('radio', `${radioText(log.radio)} - updated ${new Date().toLocaleTimeString()}`);
        keepLines(log);
        showLog();
    } catch (e) {
        setText('radio', 'Hub unreachable');
    }
}

// Empties the log of the hub, then the lines kept here: else the next request brings them back.
async function clearLog() {
    if (!confirm('Clear the log? Save it first to keep it.')) return;
    try {
        const response = await fetch('/log/clear', {method: 'POST'});
        if (!response.ok) throw new Error(response.status);
    } catch (e) {
        alert('The log could not be cleared.');
        return;
    }
    clearings++;
    kept.clear();
    lastBoot = null;    // the lines cleared before they were received are not missed ones
    showLog();
    refreshLog();
}

debug.addEventListener('toggle', refreshLog);
document.getElementById('save-log').addEventListener('click', saveLog);
document.getElementById('pets').addEventListener('submit', event => {
    const name = event.target.elements.namedItem('name');
    if (name && !name.value.trim()
        && !confirm(`Forget ${event.submitter.dataset.pet}: its name, chip and position? Its chip is then `
            + 'ignored: reading the flap no longer adds it, and Ignored chips can add it back.')) {
        event.preventDefault();
    }
    if (event.submitter?.name === 'remove'
        && !confirm(`Remove ${event.submitter.dataset.pet} from the flap? Its chip is deleted from the memory of `
            + 'the flap, so the pet cannot use it until it is added again with its button. The pet stays here.')) {
        event.preventDefault();
        return;
    }
    const select = event.target.elements.access;
    if ((select?.value === 'Keep Out' || select?.value === 'Locked')
        && !confirm(`${select.value} for ${event.submitter.dataset.pet}: it may be shut outside. Continue?`)) {
        event.preventDefault();
    }
});
document.getElementById('lock-controls').addEventListener('submit', event => {
    const mode = event.target.elements.lock.value;
    if ((mode === 'Locked' || mode === 'Keep Out')
        && !confirm(`${mode}: pets outside will not be able to come in. Continue?`)) {
        event.preventDefault();
    }
});
document.getElementById('clear-log').addEventListener('click', clearLog);
// Taking the address of a hub, or going back to the own one: that hub must stay unplugged
document.addEventListener('submit', event => {
    if (event.target.elements.use && !confirm('The flap will answer to this address: is the other hub unplugged?')) {
        event.preventDefault();
    }
});
document.getElementById('listen').addEventListener('submit', event => {
    if (listening && !confirm('Is the other hub unplugged? This one will answer the flap again.')) {
        event.preventDefault();
    }
});
document.getElementById('reset-calibration').addEventListener('submit', event => {
    if (!confirm('Forget every direction told, and how the chip numbers are read?')) event.preventDefault();
});
refreshStatus();
setInterval(refreshStatus, 10000);
setInterval(refreshLog, 3000);

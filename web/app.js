/* global mqtt */

const els = {
    brokerUrl: document.getElementById('brokerUrl'),
    deviceId: document.getElementById('deviceId'),

    connPill: document.getElementById('connPill'),
    devicePill: document.getElementById('devicePill'),
    lastMsgPill: document.getElementById('lastMsgPill'),

    pumpOnBtn: document.getElementById('pumpOnBtn'),
    pumpOffBtn: document.getElementById('pumpOffBtn'),
    autoBtn: document.getElementById('autoBtn'),

    emergencyOnBtn: document.getElementById('emergencyOnBtn'),
    emergencyOffBtn: document.getElementById('emergencyOffBtn'),

    refreshBtn: document.getElementById('refreshBtn'),

    scheduleEnabled: document.getElementById('scheduleEnabled'),
    scheduleList: document.getElementById('scheduleList'),
    newScheduleTime: document.getElementById('newScheduleTime'),
    addScheduleTimeBtn: document.getElementById('addScheduleTimeBtn'),
    durationMin: document.getElementById('durationMin'),
    saveScheduleBtn: document.getElementById('saveScheduleBtn'),
    scheduleRefreshBtn: document.getElementById('scheduleRefreshBtn'),

    threshold: document.getElementById('threshold'),
    saveThresholdBtn: document.getElementById('saveThresholdBtn'),

    pumpState: document.getElementById('pumpState'),
    modeState: document.getElementById('modeState'),
    emergencyState: document.getElementById('emergencyState'),
    moistureState: document.getElementById('moistureState'),
    deviceTime: document.getElementById('deviceTime'),
    rssi: document.getElementById('rssi'),
    ip: document.getElementById('ip'),

    log: document.getElementById('log')
};

let client = null;
let topics = null;

let lastUserEditMs = 0;
let scheduleRefreshUntilMs = 0;

let scheduleTimes = ['06:00'];
let scheduleDirty = false;

let lastDeviceState = {
    pumpActive: null,
    emergencyStop: null,
    mode: null,
    deviceOnline: null
};

let statusCheckTimeout = null;

function checkDeviceStatus() {
    if (statusCheckTimeout) {
        clearTimeout(statusCheckTimeout);
    }
    setPill(els.devicePill, 'Checking...', 'checking');
    publishCmd('status');
    statusCheckTimeout = setTimeout(() => {
        setPill(els.devicePill, 'Device: offline', 'offline');
        lastDeviceState.deviceOnline = false;
        statusCheckTimeout = null;
        log('Status check timed out: Device is offline');
    }, 3000);
}

function openScheduleRefreshWindow(ms = 5000) {
    scheduleRefreshUntilMs = Date.now() + ms;
}

function scheduleUiUpdatesAllowed() {
    return Date.now() < scheduleRefreshUntilMs;
}

function markUserEdit() {
    lastUserEditMs = Date.now();
}

function userEditingRecently() {
    return Date.now() - lastUserEditMs < 2500;
}

function safeSetValue(el, value) {
    // Don't overwrite while user is typing/selecting.
    if (document.activeElement === el) return;
    if (userEditingRecently()) return;
    el.value = value;
}

function normalizeTimeToken(token) {
    // Accept HH:MM or H:MM
    const t = String(token || '').trim();
    const m = /^([0-1]?\d|2[0-3]):([0-5]\d)$/.exec(t);
    if (!m) return null;
    const hh = String(m[1]).padStart(2, '0');
    const mm = m[2];
    return `${hh}:${mm}`;
}

function setScheduleTimes(nextTimes, { markDirty = false } = {}) {
    const normalized = Array.isArray(nextTimes)
        ? nextTimes.map(normalizeTimeToken).filter(Boolean)
        : [];
    const unique = Array.from(new Set(normalized)).sort();
    scheduleTimes = unique.length ? unique : ['06:00'];
    if (markDirty) scheduleDirty = true;
    renderScheduleList();
}

function renderScheduleList() {
    els.scheduleList.textContent = '';
    for (const t of scheduleTimes) {
        const wrap = document.createElement('div');
        wrap.className = 'scheduleItem';

        const pill = document.createElement('div');
        pill.className = 'pill';
        pill.dataset.state = 'idle';
        pill.textContent = t;

        const removeBtn = document.createElement('button');
        removeBtn.className = 'btn btn--tiny';
        removeBtn.type = 'button';
        removeBtn.textContent = 'Remove Time';
        removeBtn.addEventListener('click', () => {
            setScheduleTimes(scheduleTimes.filter((x) => x !== t), { markDirty: true });
        });

        wrap.appendChild(pill);
        wrap.appendChild(removeBtn);
        els.scheduleList.appendChild(wrap);
    }
}

function nowTime() {
    return new Date().toLocaleTimeString();
}

function log(line) {
    els.log.textContent += `[${nowTime()}] ${line}\n`;
    els.log.scrollTop = els.log.scrollHeight;
}

function setPill(el, text, state) {
    el.textContent = text;
    el.dataset.state = state;
}

function setBtnVisible(el, visible) {
    el.style.display = visible ? '' : 'none';
}

function setBtnDanger(el, on) {
    el.classList.toggle('btn--danger', !!on);
}

function updateControlsFromState() {
    const { pumpActive, emergencyStop, mode } = lastDeviceState;

    // Pump buttons: only allow the action that changes state.
    if (typeof pumpActive === 'boolean') {
        els.pumpOnBtn.disabled = pumpActive;
        els.pumpOffBtn.disabled = !pumpActive;
    }

    // Mode toggle button: label reflects target mode for easy use.
    if (typeof mode === 'string') {
        if (mode === 'AUTO') {
            els.autoBtn.textContent = 'Switch to Manual';
        } else {
            els.autoBtn.textContent = 'Enable AUTO';
        }
    }

    // Emergency: show only one button depending on current state.
    if (typeof emergencyStop === 'boolean') {
        if (emergencyStop) {
            setBtnVisible(els.emergencyOnBtn, false);
            setBtnVisible(els.emergencyOffBtn, true);
            els.emergencyOffBtn.textContent = 'Clear Emergency';
            setBtnDanger(els.emergencyOffBtn, false);
        } else {
            setBtnVisible(els.emergencyOnBtn, true);
            setBtnVisible(els.emergencyOffBtn, false);
            els.emergencyOnBtn.textContent = 'Emergency Stop';
            setBtnDanger(els.emergencyOnBtn, true);
        }
    }
}

function safeDeviceId(raw) {
    return String(raw || '')
        .trim()
        .replace(/\s+/g, '-')
        .replace(/[^a-zA-Z0-9._-]/g, '');
}

function buildTopics(deviceId) {
    const base = `irrigation/${deviceId}`;
    return {
        base,
        cmd: `${base}/cmd`,
        config: `${base}/config`,
        telemetry: `${base}/telemetry`,
        availability: `${base}/availability`
    };
}

function setConnectedUi(connected) {
    const controls = [
        els.pumpOnBtn, els.pumpOffBtn, els.autoBtn,
        els.emergencyOnBtn, els.emergencyOffBtn,
        els.refreshBtn,
        els.scheduleRefreshBtn,
        els.addScheduleTimeBtn,
        els.saveScheduleBtn,
        els.saveThresholdBtn
    ];
    for (const b of controls) b.disabled = !connected;

    // Adding/removing times can be done offline; saving/refresh requires connection.
    els.addScheduleTimeBtn.disabled = false;

    setPill(els.connPill, connected ? 'Connected' : 'Disconnected', connected ? 'connected' : 'disconnected');
}

function publishJson(topic, obj, opts = {}) {
    if (!client || !client.connected) {
        log('Not connected');
        return;
    }
    const payload = JSON.stringify(obj);
    client.publish(topic, payload, { qos: 0, retain: !!opts.retain });
    log(`PUB ${obj.type || 'msg'} ${payload}`);
}

function publishCmd(cmd) {
    publishJson(topics.cmd, { type: 'cmd', cmd, ts: Date.now() }, { retain: false });
}

function publishConfig(partial) {
    publishJson(topics.config, { type: 'config', ...partial, ts: Date.now() }, { retain: true });
}

function handleTelemetry(message) {
    if (statusCheckTimeout) {
        clearTimeout(statusCheckTimeout);
        statusCheckTimeout = null;
    }
    setPill(els.devicePill, 'Device: online', 'online');
    lastDeviceState.deviceOnline = true;

    let data = null;
    try {
        data = JSON.parse(message);
    } catch {
        return;
    }

    if (typeof data.moisture === 'number') els.moistureState.textContent = `${data.moisture}%`;
    if (typeof data.pumpActive === 'boolean') els.pumpState.textContent = data.pumpActive ? 'ON' : 'OFF';
    if (typeof data.emergencyStop === 'boolean') els.emergencyState.textContent = data.emergencyStop ? 'YES' : 'NO';
    if (typeof data.mode === 'string') els.modeState.textContent = data.mode;
    if (typeof data.time === 'string') els.deviceTime.textContent = data.time;
    if (typeof data.rssi === 'number') els.rssi.textContent = `${data.rssi} dBm`;
    if (typeof data.ip === 'string') els.ip.textContent = data.ip;

    if (typeof data.moistureThreshold === 'number') safeSetValue(els.threshold, String(data.moistureThreshold));

    if (typeof data.pumpActive === 'boolean') lastDeviceState.pumpActive = data.pumpActive;
    if (typeof data.emergencyStop === 'boolean') lastDeviceState.emergencyStop = data.emergencyStop;
    if (typeof data.mode === 'string') lastDeviceState.mode = data.mode;
    updateControlsFromState();

    // Schedule UI updates should only happen after a refresh (or page load),
    // and should not overwrite local unsaved edits.
    if (scheduleUiUpdatesAllowed() && !scheduleDirty) {
        if (typeof data.scheduleEnabled === 'boolean') safeSetValue(els.scheduleEnabled, String(data.scheduleEnabled));
        if (typeof data.durationMin === 'number') safeSetValue(els.durationMin, String(data.durationMin));

        if (Array.isArray(data.scheduleTimes)) {
            setScheduleTimes(data.scheduleTimes, { markDirty: false });
        }
    }
}

function connect() {
    const brokerUrl = String(els.brokerUrl.value || '').trim();
    const deviceId = safeDeviceId(els.deviceId.value);
    if (!brokerUrl) {
        alert('Broker URL is required');
        return;
    }
    if (!deviceId) {
        alert('Device ID is required');
        return;
    }

    topics = buildTopics(deviceId);

    setPill(els.devicePill, 'Device: unknown', 'unknown');
    setPill(els.lastMsgPill, 'Last msg: —', 'idle');

    const clientId = `web-${deviceId}-${Math.random().toString(16).slice(2)}`;
    log(`Connecting as ${clientId}...`);

    client = mqtt.connect(brokerUrl, {
        clientId,
        clean: true,
        keepalive: 30,
        reconnectPeriod: 1500
    });

    client.on('connect', () => {
        setConnectedUi(true);
        log('Connected');

        client.subscribe([topics.telemetry, topics.availability, topics.config], { qos: 0 }, (err) => {
            if (err) log(`SUB error: ${err.message || err}`);
            else log('Subscribed');
        });

        // Treat initial status as a refresh so the schedule shows the last device config.
        openScheduleRefreshWindow(6000);
        checkDeviceStatus();
    });

    client.on('reconnect', () => {
        log('Reconnecting...');
    });

    client.on('close', () => {
        setConnectedUi(false);
        setPill(els.devicePill, 'Device: unknown', 'unknown');
        if (statusCheckTimeout) {
            clearTimeout(statusCheckTimeout);
            statusCheckTimeout = null;
        }
        // Keep last state shown, but ensure both emergency buttons aren't stuck hidden.
        setBtnVisible(els.emergencyOnBtn, true);
        setBtnVisible(els.emergencyOffBtn, true);
        log('Disconnected');
    });

    client.on('error', (err) => {
        log(`Error: ${err.message || err}`);
    });

    client.on('message', (topic, payloadBuf) => {
        const payload = payloadBuf.toString();
        setPill(els.lastMsgPill, `Last msg: ${topic.split('/').slice(-1)[0]}`, 'fresh');
        setTimeout(() => setPill(els.lastMsgPill, els.lastMsgPill.textContent, 'idle'), 700);

        if (topic === topics.availability) {
            const val = payload.trim().toLowerCase();
            // We ignore unsolicited availability updates to let the Refresh Status button 
            // be the sole updater of the online/offline status, preventing constant UI resets.
            log(`RX availability (ignored): ${payload}`);
            return;
        }

        if (topic === topics.telemetry) {
            handleTelemetry(payload);
            return;
        }

        if (topic === topics.config) {
            // Device may echo config (retained). Update UI if provided.
            try {
                const cfg = JSON.parse(payload);
                if (typeof cfg.moistureThreshold === 'number') safeSetValue(els.threshold, String(cfg.moistureThreshold));
                if (scheduleUiUpdatesAllowed() && !scheduleDirty) {
                    if (typeof cfg.scheduleEnabled === 'boolean') safeSetValue(els.scheduleEnabled, String(cfg.scheduleEnabled));
                    if (typeof cfg.durationMin === 'number') safeSetValue(els.durationMin, String(cfg.durationMin));
                    if (Array.isArray(cfg.scheduleTimes)) {
                        setScheduleTimes(cfg.scheduleTimes, { markDirty: false });
                    }
                }
            } catch {
                // ignore
            }
        }
    });
}

function disconnect() {
    if (statusCheckTimeout) {
        clearTimeout(statusCheckTimeout);
        statusCheckTimeout = null;
    }
    if (!client) return;
    client.end(true);
    client = null;
}

els.pumpOnBtn.addEventListener('click', () => publishCmd('pump_on'));
els.pumpOffBtn.addEventListener('click', () => publishCmd('pump_off'));
els.autoBtn.addEventListener('click', () => {
    // Toggle based on current mode for easier use.
    if (lastDeviceState.mode === 'AUTO') {
        publishCmd('pump_off');
    } else {
        publishCmd('auto');
    }
});

els.emergencyOnBtn.addEventListener('click', () => publishCmd('emergency_on'));
els.emergencyOffBtn.addEventListener('click', () => publishCmd('emergency_off'));

els.refreshBtn.addEventListener('click', () => {
    checkDeviceStatus();
});

els.saveScheduleBtn.addEventListener('click', () => {
    const enabled = els.scheduleEnabled.value === 'true';
    const durationMin = Number(els.durationMin.value || 10);

    const times = scheduleTimes.slice();
    if (!times.length) {
        alert('Add at least one time');
        return;
    }

    if (!Number.isFinite(durationMin) || durationMin < 1 || durationMin > 180) {
        alert('Duration must be 1..180');
        return;
    }

    publishConfig({ scheduleEnabled: enabled, scheduleTimes: times, durationMin });
    openScheduleRefreshWindow(6000);
    publishCmd('status');
    scheduleDirty = false;
});

els.saveThresholdBtn.addEventListener('click', () => {
    const moistureThreshold = Number(els.threshold.value || 35);
    if (!Number.isFinite(moistureThreshold) || moistureThreshold < 0 || moistureThreshold > 100) {
        alert('Threshold must be 0..100');
        return;
    }
    publishConfig({ moistureThreshold });
    publishCmd('status');
});

// Mark recent edits so incoming telemetry/config won't clobber inputs.
[els.scheduleEnabled, els.durationMin, els.threshold].forEach((el) => {
    el.addEventListener('input', markUserEdit);
    el.addEventListener('change', markUserEdit);
    el.addEventListener('focus', markUserEdit);
});

els.newScheduleTime.addEventListener('input', markUserEdit);
els.newScheduleTime.addEventListener('change', markUserEdit);

els.addScheduleTimeBtn.addEventListener('click', () => {
    const norm = normalizeTimeToken(els.newScheduleTime.value);
    if (!norm) {
        alert('Time must be HH:MM');
        return;
    }
    setScheduleTimes([...scheduleTimes, norm], { markDirty: true });
});

els.scheduleRefreshBtn.addEventListener('click', () => {
    // Refresh overwrites local edits with device config.
    scheduleDirty = false;
    openScheduleRefreshWindow(6000);
    checkDeviceStatus();
});

// Initial UI state
setConnectedUi(false);
renderScheduleList();

// Initial controls state
updateControlsFromState();

// Auto-connect on load
connect();

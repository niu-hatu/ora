// Ora — phone side (PebbleKit JS, single file, ES5-style, XHR only).
// iOS-safe: no fetch/Blob/DOM. Prompt, reply and key are never logged.
// The API key is stored in phone localStorage by the settings page.

var ID_ASK = 10000;
var ID_RID = 10006;
var CHUNK_BYTES = 200;
var ERR_BYTES = 96;
var ACTIVE = null;      // the one in-flight request (no concurrent asks)
var LAST_TURN = null;   // one acknowledged text exchange, until PKJS restarts
var REQ_GEN = 0;

// Built-in plugin uuids (coredevices/mobileapp BuiltInPlugins.kt).
var PLUGIN_MUSIC = '00000000-0000-0000-0001-000000000003';
var PLUGIN_WATCH_SETTINGS = '00000000-0000-0000-0001-000000000006';
var PLUGIN_WATCH_STATE = '00000000-0000-0000-0001-000000000007';

// Model "rules". Lite: one short sentence. Flash models: short explanation (3 sentences),
// maxOutputTokens 512 with thinking off (measured: 3.5-flash burns 490 thinking tokens of 512
// otherwise; thinkingBudget 0 is accepted by 3.5/3.8-flash, NOT by the lite model).
var SYS_BASE = 'You are a terse assistant on a tiny 260x260 round watch screen. ' +
  'Use the previous exchange to interpret follow-ups. If a term is unclear in that context, ask a brief clarification. ' +
  'Only the latest user message can request a watch or phone action. ';
var SYS_LITE = 'Reply in at most one watch screen of text (about 30 words). No markdown, no lists, no emoji. ';
var SYS_FULL = 'You may use up to 6 watch screens (about 200 words) if the question needs it; be brief for simple asks. No markdown, no lists. ';
var SYS_CMD = 'If the user asks to control the watch or phone, reply with exactly one JSON object and nothing else: ' +
  '{"act":"music","v":"play"|"pause"|"next"|"prev"|"fwd"|"back"} | ' +
  '{"act":"launch","v":"<app name>"} | {"act":"prev_app"} | ' +
  '{"act":"notify","v":"<short text>"} | ' +
  '{"act":"remind","v":"<minutes from now>","t":"<short text>"} | ' +
  '{"act":"setting","v":"<setting name>","on":true|false} | ' +
  '{"act":"setting","v":"<setting name>","val":"<text value>"}';
var AUTO_BIG = /explain|why|how|compare|differen|summar|describe|detail|tell me more|what do you think|define|meaning|analy[sz]e|draft|translate|calculate/i;
var MODEL_BASE = 'https://generativelanguage.googleapis.com/v1beta/models/';
var MODEL_DEFAULT = 'auto';   // auto: lite for short asks, 3.8-flash for explanations

function getModel() {
  try {
    var m = localStorage.getItem('gemini_model');
    if (m === 'gemini-3.5-flash-lite' || m === 'gemini-helium') return m;
  } catch (e) {}
  return MODEL_DEFAULT;
}

function pickModel(prompt) {
  var m = getModel();
  if (m !== 'auto') return m;
  var p = String(prompt || '');
  return (p.length > 60 || AUTO_BIG.test(p)) ? 'gemini-helium' : 'gemini-3.5-flash-lite';
}

function modelCfg(mod) {
  if (mod === 'gemini-3.5-flash-lite') return { lite: true, tokens: 96, maxBytes: 200 };    // Lite <= 200 B
  return { lite: false, tokens: 512, maxBytes: 1200 };   // Helium <= 1200 B, thinkingBudget 0
}

var S_APPS = [];      // {uuid, name} from the watch/app source
var S_SETTINGS = {};  // instanceId -> {id, name, kind}

function getKey() {
  try {
    var k = localStorage.getItem('gemini_key');
    if (k) return k;
  } catch (e) {}
  return '';
}

// Note: the phone app hands PKJS payload keys as message-key *names* ("ASK"), not numeric ids.
function send(obj) {
  try {
    Pebble.sendAppMessage(obj, function () {}, function (e) {
      console.log('appmsg failed');
    });
  } catch (e) { console.log('appmsg ex'); }
}

// ---- UTF-8 byte-safe helpers (never split a code point or surrogate pair) ----

function utf8Info(str, i) {
  var c = str.charCodeAt(i);
  if (c >= 0xD800 && c <= 0xDBFF && i + 1 < str.length) {
    var d = str.charCodeAt(i + 1);
    if (d >= 0xDC00 && d <= 0xDFFF) return { units: 2, bytes: 4 };
  }
  if (c < 0x80) return { units: 1, bytes: 1 };
  if (c < 0x800) return { units: 1, bytes: 2 };
  return { units: 1, bytes: 3 };
}

function utf8Len(str) {
  var bytes = 0, i = 0;
  while (i < str.length) {
    var info = utf8Info(str, i);
    bytes += info.bytes;
    i += info.units;
  }
  return bytes;
}

function utf8Limit(str, maxBytes) {
  var bytes = 0, i = 0;
  while (i < str.length) {
    var info = utf8Info(str, i);
    if (bytes + info.bytes > maxBytes) break;
    bytes += info.bytes;
    i += info.units;
  }
  return str.slice(0, i);
}

function utf8Chunks(str, maxBytes) {
  var out = [], start = 0, bytes = 0, i = 0;
  while (i < str.length) {
    var info = utf8Info(str, i);
    if (bytes + info.bytes > maxBytes && i > start) {
      out.push(str.slice(start, i));
      start = i;
      bytes = 0;
    }
    bytes += info.bytes;
    i += info.units;
  }
  if (i > start) out.push(str.slice(start, i));
  return out;
}

function sanitizeText(s) {
  return String(s == null ? '' : s).replace(/\u0000+/g, ' ');
}

function beginRequest(rid) {
  REQ_GEN++;
  ACTIVE = { rid: rid, gen: REQ_GEN, done: false };
  return ACTIVE;
}

function isActive(req) {
  return !!(req && ACTIVE === req && !req.done);
}

function finishRequest(req) {
  if (!req) return;
  req.done = true;
  if (ACTIVE === req) ACTIVE = null;
}

// Send one AppMessage at a time, advancing only on the watch ACK; no retries.
function sendChunks(req, chunks, idx) {
  if (!isActive(req)) return;
  if (idx >= chunks.length) {
    if (req.turn) LAST_TURN = req.turn;
    finishRequest(req);
    return;
  }
  var obj = { REPLY: chunks[idx], SEQ: idx, DONE: idx === chunks.length - 1 ? 1 : 0, RID: req.rid };
  var settled = false;
  var ok = function () {
    if (settled) return;
    settled = true;
    if (!isActive(req)) return;
    sendChunks(req, chunks, idx + 1);
  };
  var bad = function () {
    if (settled) return;
    settled = true;
    if (!isActive(req)) return;
    fail(req, 'Send failed');
  };
  try {
    Pebble.sendAppMessage(obj, ok, bad);
  } catch (e) { bad(e); }
}

function fail(req, msg) {
  if (!isActive(req)) return;
  var text = utf8Limit(sanitizeText(msg || 'Error').replace(/\s+/g, ' ').trim(), ERR_BYTES);
  if (!text) text = 'Error';
  console.log('ask failed: ' + text);
  finishRequest(req);
  try {
    Pebble.sendAppMessage({ ERR: text, RID: req.rid }, function () {}, function () {
      console.log('err send failed');
    });
  } catch (e) { console.log('err send ex'); }
}

function replyOne(req, t) {
  if (!isActive(req)) return;
  var text = utf8Limit(sanitizeText(t), CHUNK_BYTES);
  if (!text) text = 'Done';
  sendChunks(req, [text], 0);
}

// ---- plugin actions ---------------------------------------------------------

function invoke(plugin, action, args, req) {
  console.log('act ' + action);
  var fin = function (txt, ok) {
    if (!isActive(req)) return;
    console.log('act ' + action + (ok ? ' ok' : ' failed'));
    if (ok) replyOne(req, txt || 'Done');
    else replyOne(req, 'x ' + (txt || 'failed'));
  };
  try {
    Promise.resolve(Pebble.invokeAction({ plugin: plugin, action: action, args: args || {} }))
      .then(function (r) {
        if (!isActive(req)) return;
        var ok = !!(r && r.ok);
        fin(ok ? (r.text || 'Done') : ((r && (r.code || r.message)) || 'failed'), ok);
      }, function (e) {
        if (!isActive(req)) return;
        fin((e && (e.code || e.message)) || 'error', false);
      });
  } catch (e) { fin('error', false); }
}

function doAction(a, req) {
  try {
    switch (a.act) {
      case 'music': {
        var v = String(a.v || '').toLowerCase();
        if (v === 'play' || v === 'pause') return invoke(PLUGIN_MUSIC, 'set_playing', { on: v === 'play' }, req);
        if (v === 'next') return invoke(PLUGIN_MUSIC, 'next_track', {}, req);
        if (v === 'prev' || v === 'previous') return invoke(PLUGIN_MUSIC, 'previous_track', {}, req);
        if (v === 'fwd') return invoke(PLUGIN_MUSIC, 'next_track', {}, req);
        if (v === 'back') return invoke(PLUGIN_MUSIC, 'previous_track', {}, req);
        return replyOne(req, 'x bad music cmd');
      }
      case 'launch': {
        var want = String(a.v || '').toLowerCase();
        for (var i = 0; i < S_APPS.length; i++) {
          if (S_APPS[i].name.toLowerCase().indexOf(want) >= 0) {
            return invoke(PLUGIN_WATCH_STATE, 'launch_app',
                          { item: 'app', instanceId: S_APPS[i].uuid, uuid: S_APPS[i].uuid }, req);
          }
        }
        return replyOne(req, 'x app not found');
      }
      case 'prev_app':
        return invoke(PLUGIN_WATCH_STATE, 'launch_previous_app', {}, req);
      case 'notify':
        if (Pebble.showSimpleNotificationOnPebble) {
          Pebble.showSimpleNotificationOnPebble('PBX Chat', String(a.v || '').slice(0, 120));
          return replyOne(req, 'notify sent');
        }
        return replyOne(req, 'x no notify');
      case 'remind': {
        var mins = Number(a.v) || 0;
        if (mins <= 0) mins = 1;
        if (Pebble.insertTimelinePin) {
          Pebble.insertTimelinePin({
            id: 'pbx-' + Date.now(),
            time: new Date(Date.now() + mins * 60000).toISOString(),
            layout: { type: 'genericPin', title: String(a.t || 'Reminder').slice(0, 64),
                      tinyIcon: 'system://images/NOTIFICATION_FLAG' }
          });
          return replyOne(req, 'reminder in ' + mins + ' min');
        }
        return replyOne(req, 'x no timeline');
      }
      case 'setting': {
        var name = String(a.v || '').toLowerCase();
        var wantBool = a.on !== undefined;
        var hit = null, soft = null;
        for (var id in S_SETTINGS) {
          if (!S_SETTINGS.hasOwnProperty(id)) continue;
          var st = S_SETTINGS[id];
          var nm = st.name.toLowerCase();
          if (nm === name) {
            if (!soft) soft = st;
            if (!wantBool || st.kind === 'switch_setting') { hit = st; break; }
          } else if (nm.indexOf(name) >= 0 && !soft) {
            soft = st;
          }
        }
        if (!hit) hit = soft;
        if (!hit) return replyOne(req, 'x setting not found');
        if (hit.kind === 'switch_setting') {
          return invoke(PLUGIN_WATCH_SETTINGS, 'set_on', { instanceId: hit.id, on: !!a.on }, req);
        }
        return invoke(PLUGIN_WATCH_SETTINGS, 'set_value',
                      { instanceId: hit.id,
                        value: a.val !== undefined ? String(a.val) : (a.on ? 'on' : 'off') }, req);
      }
      default:
        return replyOne(req, 'x unknown act');
    }
  } catch (e) { replyOne(req, 'x error'); }
}

// ---- Gemini call ------------------------------------------------------------

// ---- context: local time, coarse location, current weather ------------------
// Cached in localStorage for 15 min so a burst of questions costs one GPS/HTTP.

function pad2(n) { return n < 10 ? '0' + n : '' + n; }

function timeCtx() {
  var d = new Date();
  var off = -d.getTimezoneOffset() / 60;
  return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
         pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ' local (UTC' + (off >= 0 ? '+' : '') + off + ')';
}

function getGeo(cb) {
  try {
    var c = JSON.parse(localStorage.getItem('geo') || 'null');
    if (c && Date.now() - c.ts < 900000) return cb(c);
  } catch (e) {}
  try {
    if (!navigator.geolocation || !navigator.geolocation.getCurrentPosition) return cb(null);
    var done = false;
    var fin = function (g) { if (!done) { done = true; cb(g); } };
    setTimeout(function () { fin(null); }, 7000);
    navigator.geolocation.getCurrentPosition(function (pos) {
      var g = { lat: pos.coords.latitude, lon: pos.coords.longitude, ts: Date.now() };
      try { localStorage.setItem('geo', JSON.stringify(g)); } catch (e) {}
      fin(g);
    }, function () { fin(null); }, { enableHighAccuracy: false, timeout: 6000, maximumAge: 300000 });
  } catch (e) { cb(null); }
}

function getWeather(g, cb) {
  try {
    var c = JSON.parse(localStorage.getItem('wx') || 'null');
    if (c && Date.now() - c.ts < 900000) return cb(c.txt);
  } catch (e) {}
  var x = new XMLHttpRequest();
  x.open('GET', 'https://api.open-meteo.com/v1/forecast?latitude=' + g.lat.toFixed(2) +
         '&longitude=' + g.lon.toFixed(2) + '&current=temperature_2m,weather_code', true);
  x.onload = function () {
    if (x.status !== 200) return cb('');
    try {
      var cur = (JSON.parse(x.responseText) || {}).current || {};
      if (cur.temperature_2m === undefined) return cb('');
      var txt = cur.temperature_2m + '\u00b0C, WMO code ' + cur.weather_code;
      try { localStorage.setItem('wx', JSON.stringify({ ts: Date.now(), txt: txt })); } catch (e) {}
      cb(txt);
    } catch (e) { cb(''); }
  };
  x.onerror = function () { cb(''); };
  try { x.send(); } catch (e) { cb(''); }
}

function buildContext(cb) {
  var ctx = 'Local time: ' + timeCtx();
  getGeo(function (g) {
    if (!g) return cb(ctx);
    ctx += '. User is near ' + g.lat.toFixed(2) + ', ' + g.lon.toFixed(2) + ' (approx)';
    getWeather(g, function (w) {
      if (w) ctx += '. Current weather there: ' + w;
      cb(ctx);
    });
  });
}

function ask(prompt, req) {
  if (!isActive(req)) return;
  var key = getKey();
  if (!key) { fail(req, 'No API key'); return; }
  buildContext(function (ctx) {
    if (!isActive(req)) return;
    sendAsk(prompt, ctx, key, req);
  });
}

function sendAsk(prompt, ctx, key, req) {
  if (!isActive(req)) return;
  var xhr = new XMLHttpRequest();
  var mod = pickModel(prompt);
  var cfg = modelCfg(mod);
  var current = { role: 'user', parts: [{ text: prompt }] };
  console.log('model ' + mod);
  xhr.open('POST', MODEL_BASE + mod + ':generateContent', true);
  xhr.setRequestHeader('Content-Type', 'application/json');
  xhr.setRequestHeader('x-goog-api-key', key);
  xhr.onload = function () {
    if (!isActive(req)) return;
    if (xhr.status !== 200) { fail(req, 'HTTP ' + xhr.status); return; }
    var text = '';
    try {
      var j = JSON.parse(xhr.responseText);
      var parts = j.candidates[0].content.parts;
      for (var i = 0; i < parts.length; i++) {
        if (parts[i].text) text += parts[i].text;
      }
    } catch (e) { fail(req, 'Parse error'); return; }
    if (!isActive(req)) return;
    text = sanitizeText(text);

    // A command? (JSON object with an "act" field; tolerate ``` fences)
    var raw = text.trim().replace(/^```[a-zA-Z]*\s*/, '').replace(/\s*```$/, '').trim();
    if (raw.charAt(0) === '{') {
      try {
        var act = JSON.parse(raw);
        if (act && act.act) {
          console.log('cmd ' + String(act.act).slice(0, 16));
          doAction(act, req);
          return;
        }
      } catch (e) { /* not JSON: treat as text */ }
    }

    text = text.replace(/\s+/g, ' ').replace(/^["']+|["']+$/g, '').trim();
    text = utf8Limit(text, cfg.maxBytes);
    if (!text) { fail(req, 'Empty reply'); return; }
    var chunks = utf8Chunks(text, CHUNK_BYTES);
    if (!chunks.length) { fail(req, 'Empty reply'); return; }
    req.turn = [current, { role: 'model', parts: [{ text: text }] }];
    console.log('reply chunks ' + chunks.length);
    sendChunks(req, chunks, 0);
  };
  xhr.onerror = function () {
    if (!isActive(req)) return;
    fail(req, 'Network error');
  };
  try {
    var gcfg = { maxOutputTokens: cfg.tokens, temperature: 0.4 };
    if (!cfg.lite) gcfg.thinkingConfig = { thinkingBudget: 0 };
    xhr.send(JSON.stringify({
      systemInstruction: { parts: [{ text: SYS_BASE + (cfg.lite ? SYS_LITE : SYS_FULL) + SYS_CMD +
        ' Context (use it when relevant, never repeat it verbatim): ' + ctx + '.' }] },
      contents: (LAST_TURN || []).concat(current),
      generationConfig: gcfg
    }));
  } catch (e) { fail(req, 'Send error'); }
}

// ---- watch theme accent + source caches (plugin sources) --------------------

var ACCENT = {
  'Sunset Orange': 0xF5, 'Chrome Yellow': 0xF8, 'Yellow': 0xFC, 'Green': 0xCC,
  'Cyan': 0xCF, 'Vivid Cerulean': 0xCB, 'Baby Blue Eyes': 0xEB,
  'Lavender Indigo': 0xE7, 'Shocking Pink': 0xF7, 'Brilliant Rose': 0xF6
};

function shortText(node) {
  return node && node.shortText && typeof node.shortText.text === 'string' ? node.shortText.text : '';
}

function onTextSettings(env) {
  var ins = (env && env.instances) || [];
  for (var i = 0; i < ins.length; i++) {
    var it = ins[i];
    var nm = shortText(it.properties && it.properties.name);
    S_SETTINGS[it.instanceId] = { id: it.instanceId, name: nm || it.instanceId, kind: 'text_setting' };
    if (it.instanceId === 'themeHighlightColor') {
      var t = shortText(it.properties && it.properties.value) || nm;
      var v = ACCENT[t];
      if (v) { send({ ACCENT: v }); console.log('accent: ' + t); }
      else console.log('accent: unknown colour "' + t + '"');
    }
  }
}

function onSettingsOf(kind) {
  return function (env) {
    var ins = (env && env.instances) || [];
    for (var i = 0; i < ins.length; i++) {
      var it = ins[i];
      var nm = shortText(it.properties && it.properties.name);
      S_SETTINGS[it.instanceId] = { id: it.instanceId, name: nm || it.instanceId, kind: kind };
    }
    console.log(kind + ' cached: ' + ins.length);
    if (kind === 'switch_setting') {
      var names = [];
      for (var k in S_SETTINGS) if (S_SETTINGS.hasOwnProperty(k) && S_SETTINGS[k].kind === kind) names.push(S_SETTINGS[k].name);
      console.log('switches: ' + names.slice(0, 14).join(' | ').slice(0, 180));
    }
  };
}

function onApps(env) {
  var ins = (env && env.instances) || [];
  S_APPS = [];
  for (var i = 0; i < ins.length; i++) {
    var nm = shortText(ins[i].properties && ins[i].properties.name);
    if (nm) S_APPS.push({ uuid: ins[i].instanceId, name: nm });
  }
  console.log('apps cached: ' + S_APPS.length);
}

function sub(category, item, onData, tag) {
  try {
    Pebble.subscribeToSource({
      category: category, item: item, onData: onData,
      onError: function (e) { console.log(tag + ' err ' + ((e && e.message) || e)); }
    });
  } catch (e) { console.log(tag + ' ex ' + e); }
}

Pebble.addEventListener('ready', function () {
  ACTIVE = null;
  console.log('pkjs ready, key ' + (getKey() ? 'set' : 'missing'));
  if (!Pebble.subscribeToSource) { console.log('no subscribeToSource'); return; }
  sub('watch', 'text_setting', onTextSettings, 'text_setting');
  sub('watch', 'switch_setting', onSettingsOf('switch_setting'), 'switch_setting');
  sub('watch', 'number_setting', onSettingsOf('number_setting'), 'number_setting');
  sub('watch', 'app', onApps, 'app');
  sub('music', 'track', function (env) {
    var ins = (env && env.instances) || [];
    for (var i = 0; i < ins.length; i++) {
      var pr = ins[i].properties || {};
      console.log('track: ' + shortText(pr.title) + ' - ' + shortText(pr.artist) + ' playing=' + (pr.playing && pr.playing.boolean ? pr.playing.boolean.value : '?'));
    }
  }, 'track');
});

Pebble.addEventListener('appmessage', function (e) {
  var d = (e && e.payload) || {};
  var p = d.ASK !== undefined ? d.ASK : d[ID_ASK];
  var ridVal = d.RID !== undefined ? d.RID : d[ID_RID];
  if (typeof p === 'string' && p.length) {
    var rid = Number(ridVal);
    if (!isFinite(rid) || rid <= 0 || Math.floor(rid) !== rid) {
      console.log('rx ask missing RID');
      return;
    }
    var req = beginRequest(rid);
    console.log('ask rx ' + utf8Len(p) + ' B');
    ask(p, req);
  } else {
    console.log('rx no ASK: keys=[' + Object.keys(d).join(',') + ']');
  }
});

// Settings page bridge (manifest v2 configPage): save model/key, status, confirmed clear.
Pebble.addEventListener('configmessage', function (e) {
  // mobileapp 2.2.0.5 libpebble3/src/androidMain/assets/startup.js:278
  var m = (e && e.data) || {};
  var type = m.type;
  console.log('cfg rx type=' + type);

  function reply(ok, err) {
    if (!e || typeof e.respond !== 'function') return;
    var hasKey = !!getKey();
    var out = { ok: ok, hasKey: hasKey, source: hasKey ? 'phone' : 'none', model: getModel() };
    if (!ok && err) out.error = err;
    try { e.respond(out); } catch (x) {}
  }

  try {
    if (type === 'status') {
      reply(true, '');
    } else if (type === 'save') {
      var model = String(m.model || '');
      if (model !== 'auto' && model !== 'gemini-3.5-flash-lite' && model !== 'gemini-helium') {
        reply(false, 'Bad model');
        return;
      }
      var keyVal = typeof m.key === 'string' ? m.key.trim() : '';
      try {
        localStorage.setItem('gemini_model', model);
        if (keyVal) localStorage.setItem('gemini_key', keyVal);  // blank keeps stored key
        reply(true, '');
      } catch (x) { reply(false, 'Save failed'); }
    } else if (type === 'setModel') {
      var mm = String(m.model || '');
      if (mm !== 'auto' && mm !== 'gemini-3.5-flash-lite' && mm !== 'gemini-helium') {
        reply(false, 'Bad model');
        return;
      }
      try { localStorage.setItem('gemini_model', mm); reply(true, ''); }
      catch (x) { reply(false, 'Model save failed'); }
    } else if (type === 'setKey') {
      var k = typeof m.key === 'string' ? m.key.trim() : '';
      try {
        if (k) localStorage.setItem('gemini_key', k);  // blank preserves the stored key
        reply(true, '');
      } catch (x) { reply(false, 'Key save failed'); }
    } else if (type === 'clearKey') {
      try { localStorage.removeItem('gemini_key'); reply(true, ''); }
      catch (x) { reply(false, 'Clear failed'); }
    } else {
      reply(false, 'Unknown config type');
    }
  } catch (err) {
    reply(false, 'Config failed');
  }
});

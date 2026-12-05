'use strict';
// AVS (wasm) as a 1:1 P2P call peer, driven by test/p2p/run.py:
//   GET  /config      convid, userid, clientid, role, duration, video
//   GET  /recv        wcall messages from the other peer (long poll)
//   POST /send        a wcall message for the other peer
//   POST /log         AVS and page log lines
//   POST /result      final report (stats), once
// The @wireapp/avs package is CommonJS; a small require() shim loads it
// from /avs/ (its dist directory).

const AVS_MODULES = ['avs_wcall', 'avs_core', 'avs_pc', 'avs_scan',
                     'avs_connection_test', 'avs_network_quality_stats'];
const sources = {};
const cache = {};

function shimRequire(name) {
  const key = name.replace(/^\.\//, '').replace(/\.js$/, '');
  if (cache[key])
    return cache[key].exports;
  if (!(key in sources))
    throw new Error('module not available: ' + name);
  const module = {exports: {}};
  cache[key] = module;
  new Function('module', 'exports', 'require', sources[key])(
    module, module.exports, shimRequire);
  return module.exports;
}

let logq = [];
function log(s) {
  const line = (performance.now() / 1000).toFixed(3) + ' ' + s;
  document.getElementById('log').textContent += line + '\n';
  logq.push(line);
}
setInterval(() => {
  if (!logq.length)
    return;
  const body = logq.join('\n');
  logq = [];
  fetch('/log', {method: 'POST', body: body}).catch(() => {});
}, 200);

let resultSent = false;
async function sendResult(res) {
  if (resultSent)
    return;
  resultSent = true;
  await fetch('/log', {method: 'POST', body: logq.join('\n')});
  logq = [];
  await fetch('/result', {method: 'POST',
                          body: JSON.stringify(res)});
}

async function collectStats(w, convid) {
  const out = {transport: null, pair: null, inbound: [], outbound: []};
  const reports = await w.getStats(convid);
  for (const r of reports || []) {
    const byId = new Map();
    r.stats.forEach(s => byId.set(s.id, s));
    r.stats.forEach(s => {
      if (s.type === 'transport' && s.dtlsState) {
        out.transport = Object.assign({}, s);
        const pair = byId.get(s.selectedCandidatePairId);
        if (pair) {
          const loc = byId.get(pair.localCandidateId) || {};
          const rem = byId.get(pair.remoteCandidateId) || {};
          out.pair = {local: loc.candidateType + '/' + loc.protocol,
                      remote: rem.candidateType + '/' + rem.protocol};
        }
      }
      else if (s.type === 'inbound-rtp') {
        out.inbound.push({kind: s.kind, packets: s.packetsReceived,
                          bytes: s.bytesReceived,
                          framesDecoded: s.framesDecoded});
      }
      else if (s.type === 'outbound-rtp') {
        out.outbound.push({kind: s.kind, packets: s.packetsSent,
                           bytes: s.bytesSent,
                           framesEncoded: s.framesEncoded});
      }
    });
  }
  return out;
}

// Audio check. We send a tone at cfg.sendHz instead of Chrome's fake
// microphone beep, and analyze the received audio: every 100 ms, find the
// strongest frequency and how far it stands above the rest of the
// spectrum.
let audioCtx = null;
function getAudioCtx() {
  if (!audioCtx)
    audioCtx = new AudioContext();
  return audioCtx;
}

function toneStream(hz) {
  const ctx = getAudioCtx();
  const osc = ctx.createOscillator();
  const gain = ctx.createGain();
  osc.frequency.value = hz;
  gain.gain.value = 0.25;
  const dst = ctx.createMediaStreamDestination();
  osc.connect(gain).connect(dst);
  osc.start();
  return dst.stream;
}

const toneRx = {windows: 0, silent: 0, peaks: {}, expectedWindows: 0,
                otherWindows: 0, streams: 0};
let toneAn = null;
let toneSrc = null;
// AVS hands over a new stream after every renegotiation (UPDATE); always
// analyze the newest one.
function analyzeRemote(stream, expectHz, otherHz) {
  const ctx = getAudioCtx();
  toneRx.streams++;
  if (toneSrc)
    toneSrc.disconnect();
  toneSrc = ctx.createMediaStreamSource(stream);
  if (toneAn) {
    toneSrc.connect(toneAn);
    return;
  }
  const an = ctx.createAnalyser();
  toneAn = an;
  an.fftSize = 4096;
  an.smoothingTimeConstant = 0;
  toneSrc.connect(an);
  const bins = new Float32Array(an.frequencyBinCount);
  const hzPerBin = ctx.sampleRate / an.fftSize;
  const near = (hz, target) => Math.abs(hz - target) <= 3 * hzPerBin;
  setInterval(() => {
    an.getFloatFrequencyData(bins);
    let peak = 0;
    for (let i = 1; i < bins.length; i++)
      if (bins[i] > bins[peak])
        peak = i;
    const sorted = Array.from(bins).sort((a, b) => a - b);
    const median = sorted[sorted.length >> 1];
    toneRx.windows++;
    // -100 dBFS: nothing (or digital silence) arriving
    if (bins[peak] < -100 || bins[peak] - median < 20) {
      toneRx.silent++;
      return;
    }
    const hz = Math.round(peak * hzPerBin);
    const key = String(Math.round(hz / 10) * 10);
    toneRx.peaks[key] = (toneRx.peaks[key] || 0) + 1;
    if (near(hz, expectHz))
      toneRx.expectedWindows++;
    else if (near(hz, otherHz))
      toneRx.otherWindows++;
  }, 100);
}

async function main() {
  const cfg = await (await fetch('/config')).json();
  log('config ' + JSON.stringify(cfg));

  await Promise.all(AVS_MODULES.map(async m => {
    const r = await fetch('/avs/' + m + '.js');
    if (r.ok)
      sources[m] = await r.text();
  }));
  const avs = shimRequire('./avs_wcall');
  const w = await avs.getAvsInstance();

  w.setLogHandler((level, msg) => log('avs: ' + msg.trimEnd()));
  w.init(avs.ENV.DEFAULT);
  if (cfg.pqc !== null)
    w.setDtlsPqc(cfg.pqc ? 1 : 0);

  w.setUserMediaHandler(async (convid, audio, video, ss) => {
    log('user media audio=' + audio + ' video=' + video);
    const stream = video
      ? await navigator.mediaDevices.getUserMedia({video: true})
      : new MediaStream();
    if (audio) {
      // our tone instead of the fake microphone
      toneStream(cfg.sendHz).getAudioTracks()
        .forEach(t => stream.addTrack(t));
    }
    return stream;
  });
  w.setAudioStreamHandler((convid, sid, streams) => {
    if (!streams || !streams.length)
      return;
    const a = new Audio();
    a.autoplay = true;
    a.srcObject = streams[0];
    log('received audio stream ' + streams[0].id + ', expecting ' +
        cfg.expectHz + ' Hz');
    analyzeRemote(streams[0], cfg.expectHz, cfg.sendHz);
  });
  w.setVideoStreamHandler((convid, userid, clientid, streams) => {
    log('remote video from ' + userid + '.' + clientid);
    if (streams && streams.length)
      document.getElementById('remote').srcObject = streams[0];
  });

  const callType = cfg.video ? avs.CALL_TYPE.VIDEO : avs.CALL_TYPE.NORMAL;
  const convType = avs.CONV_TYPE.ONEONONE;
  let wuser = 0;
  let estab = false;

  const finish = async (why) => {
    let stats = null;
    try {
      stats = await collectStats(w, cfg.convid);
    } catch (e) {
      log('getStats failed: ' + e);
    }
    await sendResult({why: why, estab: estab,
                      userAgent: navigator.userAgent, stats: stats,
                      tone: toneRx});
  };

  const sendh = (ctx, convid, uself, cself, targets, unused, data, len,
                 trans, myonly) => {
    fetch('/send', {method: 'POST',
                    body: JSON.stringify({userid: uself, clientid: cself,
                                          data: data})})
      .then(r => w.resp(wuser, r.ok ? 200 : 500, '', ctx))
      .catch(e => w.resp(wuser, 500, String(e), ctx));
    return 0;
  };
  const incomingh = (convid, msgTime, userid, clientid, video) => {
    log('incoming call from ' + userid + '.' + clientid);
    if (cfg.role === 'answer')
      setTimeout(() => w.answer(wuser, convid, callType, 0), 500);
  };
  const estabh = (convid, userid, clientid) => {
    log('estab with ' + userid + '.' + clientid);
    estab = true;
    if (cfg.video)
      w.setVideoSendState(wuser, convid, avs.VIDEO_STATE.STARTED);
    setTimeout(async () => {
      await finish('duration');
      w.end(wuser, convid);
    }, cfg.duration * 1000);
  };
  const closeh = (reason, convid) => {
    log('closed reason=' + reason);
    finish('closed reason=' + reason);
  };
  const cfgreqh = (wu) => {
    setTimeout(() => w.configUpdate(wu, 0,
                                    JSON.stringify({})), 0);
    return 0;
  };
  const readyh = () => {
    log('ready');
    if (cfg.role === 'call')
      setTimeout(() => w.start(wuser, cfg.convid, callType, convType,
                               0, 0), 500);
  };

  wuser = w.create(cfg.userid, cfg.clientid, readyh, sendh,
                   () => 0, incomingh, () => {}, () => {}, estabh,
                   closeh, () => {}, cfgreqh, () => {}, () => {});
  log('created wuser ' + wuser);
  setInterval(() => w.poll(), 50);

  for (;;) {
    let msgs;
    try {
      msgs = await (await fetch('/recv')).json();
    } catch (e) {
      log('recv failed: ' + e);
      return;
    }
    const now = Math.floor(Date.now() / 1000);
    for (const m of msgs) {
      log('recv from ' + m.userid + '.' + m.clientid);
      w.recvMsg(wuser, m.data, m.data.length, now, now, cfg.convid,
                m.userid, m.clientid, convType, 0);
    }
  }
}

main().catch(e => {
  log('page error: ' + (e && e.stack || e));
  sendResult({why: 'error', error: String(e && e.stack || e)});
});

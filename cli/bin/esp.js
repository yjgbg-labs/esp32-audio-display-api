#!/usr/bin/env node
import fs from 'node:fs';
import { getHost, get, post, postBinary, openWS } from '../lib/api.js';
import { readWav, writeWav, resamplePcm16, toMono16 } from '../lib/wav.js';

const args = process.argv.slice(2);
const HOST = getHost(args);
const cmd = args.shift();

function flag(name, def) {
  const i = args.indexOf(name);
  if (i >= 0 && args[i + 1] !== undefined) {
    const v = args[i + 1];
    args.splice(i, 2);
    return v;
  }
  return def;
}

function help() {
  console.log(`esp <command> [args...] [--host IP]
  status                          Show device + heap info
  text <msg> [--x N --y N --color #RRGGBB --size 1|2]
                                  Show text on layer top
  clear                           Clear all overlays
  bg <#RRGGBB>                    Set background color (full screen)
  brightness <0-255>              Set display brightness
  play <file.wav>                 Play WAV (auto-resample to 16kHz mono)
  record <file.wav> [--seconds 5] Record mic to WAV
  listen                          Live VU meter from mic
  touch                           Stream touch events

  Default host: ${HOST}  (override with --host or ESP_HOST env)`);
}

async function main() {
  switch (cmd) {
    case 'status': {
      const s = await get(HOST, '/api/status');
      console.log(s);
      break;
    }
    case 'text': {
      const msg = args.shift();
      if (!msg) { console.error('need <msg>'); process.exit(1); }
      const body = {
        msg,
        x: parseInt(flag('--x', '0')),
        y: parseInt(flag('--y', '200')),
        color: flag('--color', '#FFFFFF'),
        size: parseInt(flag('--size', '2')),
      };
      console.log(await post(HOST, '/api/display/text', body));
      break;
    }
    case 'clear': {
      console.log(await post(HOST, '/api/display/clear', {}));
      break;
    }
    case 'bg': {
      const color = args.shift();
      if (!color) { console.error('need <#RRGGBB>'); process.exit(1); }
      console.log(await post(HOST, '/api/display/color', { color }));
      break;
    }
    case 'brightness': {
      const val = parseInt(args.shift() || '');
      if (isNaN(val)) { console.error('need <0-255>'); process.exit(1); }
      console.log(await post(HOST, '/api/display/brightness', { val }));
      break;
    }
    case 'play': {
      const file = args.shift();
      if (!file) { console.error('need <file.wav>'); process.exit(1); }
      const { fmt, data } = readWav(file);
      if (fmt.format !== 1 || fmt.bitsPerSample !== 16) {
        console.error('only 16-bit PCM WAV supported'); process.exit(1);
      }
      let pcm = toMono16(data, fmt.channels);
      pcm = resamplePcm16(pcm, fmt.sampleRate, 16000);
      console.log(`sending ${pcm.length} bytes (${(pcm.length / 32000).toFixed(2)}s @ 16kHz mono)`);
      console.log(await postBinary(HOST, '/api/speaker/play', pcm));
      break;
    }
    case 'record': {
      const file = args.shift();
      if (!file) { console.error('need <file.wav>'); process.exit(1); }
      const seconds = parseFloat(flag('--seconds', '5'));
      const ws = openWS(HOST, '/ws/audio');
      const chunks = [];
      let bytes = 0;
      ws.on('open', () => console.error(`recording ${seconds}s...`));
      ws.on('message', (data, isBinary) => {
        if (!isBinary) return;
        chunks.push(data);
        bytes += data.length;
        process.stderr.write(`\r${(bytes / 32000).toFixed(2)}s captured`);
      });
      ws.on('error', e => { console.error('WS error:', e.message); process.exit(1); });
      setTimeout(() => {
        ws.close();
        const pcm = Buffer.concat(chunks);
        writeWav(file, pcm, { sampleRate: 16000, channels: 1, bitsPerSample: 16 });
        console.error(`\nsaved ${file} (${pcm.length} bytes)`);
        process.exit(0);
      }, seconds * 1000);
      break;
    }
    case 'listen': {
      const ws = openWS(HOST, '/ws/audio');
      ws.on('open', () => console.error('listening (Ctrl+C to stop)...'));
      ws.on('message', (data, isBinary) => {
        if (!isBinary) return;
        // Compute RMS over the chunk
        let sum = 0, n = data.length / 2;
        for (let i = 0; i < n; i++) {
          const s = data.readInt16LE(i * 2);
          sum += s * s;
        }
        const rms = Math.sqrt(sum / n);
        const db = 20 * Math.log10((rms + 1) / 32768);
        const bars = Math.max(0, Math.min(40, Math.round((db + 60) / 60 * 40)));
        const meter = '█'.repeat(bars) + '·'.repeat(40 - bars);
        process.stdout.write(`\r${meter} ${db.toFixed(1).padStart(6)} dB`);
      });
      ws.on('error', e => { console.error('\nWS error:', e.message); process.exit(1); });
      process.on('SIGINT', () => { ws.close(); console.error('\nbye'); process.exit(0); });
      break;
    }
    case 'touch': {
      const ws = openWS(HOST, '/ws/touch');
      ws.on('open', () => console.error('touch events (Ctrl+C to stop)...'));
      ws.on('message', data => console.log(data.toString()));
      ws.on('error', e => { console.error('WS error:', e.message); process.exit(1); });
      process.on('SIGINT', () => { ws.close(); process.exit(0); });
      break;
    }
    case 'help':
    case '-h':
    case '--help':
    case undefined:
      help();
      break;
    default:
      console.error(`unknown command: ${cmd}`);
      help();
      process.exit(1);
  }
}

main().catch(e => { console.error('error:', e.message); process.exit(1); });

// HTTP + WebSocket client for ESP32 Audio-Display API
import http from 'node:http';
import { WebSocket } from 'ws';

const DEFAULT_HOST = process.env.ESP_HOST || '10.0.0.127';

export function getHost(args) {
  const i = args.indexOf('--host');
  if (i >= 0 && args[i + 1]) {
    const h = args[i + 1];
    args.splice(i, 2);
    return h;
  }
  return DEFAULT_HOST;
}

export function request(host, method, path, body, isBinary = false) {
  return new Promise((resolve, reject) => {
    const opts = {
      host, port: 80, path, method,
      headers: {},
    };
    if (body !== undefined) {
      const buf = isBinary ? body : Buffer.from(JSON.stringify(body));
      opts.headers['Content-Length'] = buf.length;
      if (!isBinary) opts.headers['Content-Type'] = 'application/json';
    }
    const req = http.request(opts, res => {
      const chunks = [];
      res.on('data', c => chunks.push(c));
      res.on('end', () => {
        const buf = Buffer.concat(chunks);
        if (res.statusCode >= 400) {
          return reject(new Error(`HTTP ${res.statusCode}: ${buf.toString()}`));
        }
        const text = buf.toString();
        try { resolve(JSON.parse(text)); }
        catch { resolve(text); }
      });
    });
    req.on('error', reject);
    if (body !== undefined) {
      req.write(isBinary ? body : Buffer.from(JSON.stringify(body)));
    }
    req.end();
  });
}

export function get(host, path) {
  return request(host, 'GET', path);
}

export function post(host, path, body) {
  return request(host, 'POST', path, body);
}

export function postBinary(host, path, buf) {
  return request(host, 'POST', path, buf, true);
}

export function openWS(host, path) {
  return new WebSocket(`ws://${host}${path}`);
}

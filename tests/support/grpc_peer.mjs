// Model-free HTTP/2 (h2c + HTTPS ALPN h2) + HTTP/1.1 gRPC / gRPC-Web fault-injection peer.
// stdout line 1: {"port":P_h2c,"tls_port":P_h2s,"h1_port":P_h1,"ca":"<path>"}
import { spawnSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import http from 'node:http';
import http2 from 'node:http2';
import https from 'node:https';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createInterface } from 'node:readline';
import zlib from 'node:zlib';

let certDir;
function cleanup() {
  if (certDir !== undefined) rmSync(certDir, { recursive: true, force: true });
  certDir = undefined;
}
process.on('exit', cleanup);

function makeCert() {
  certDir = mkdtempSync(join(tmpdir(), 'sp-grpc-peer-'));
  const openssl = process.env.SP_OPENSSL || 'openssl';
  writeFileSync(join(certDir, 'ext.cnf'), 'subjectAltName=IP:127.0.0.1,DNS:localhost\n');
  const res = spawnSync(
    openssl,
    [
      'req', '-x509', '-newkey', 'rsa:2048', '-keyout', 'key.pem', '-out', 'cert.pem',
      '-days', '2', '-nodes', '-subj', '/CN=127.0.0.1',
      '-addext', 'subjectAltName=IP:127.0.0.1,DNS:localhost',
    ],
    { cwd: certDir, stdio: ['ignore', 'pipe', 'pipe'], timeout: 10000 },
  );
  if (res.error || res.status !== 0) {
    throw new Error(`openssl failed: ${res.stderr?.toString()}`);
  }
  return {
    key: readFileSync(join(certDir, 'key.pem')),
    cert: readFileSync(join(certDir, 'cert.pem')),
    caPath: join(certDir, 'cert.pem'),
  };
}

function encodeLpm(payload, compressed = false, flagByte = undefined) {
  const f = flagByte !== undefined ? flagByte : compressed ? 1 : 0;
  const hdr = Buffer.allocUnsafe(5);
  hdr.writeUInt8(f, 0);
  hdr.writeUInt32BE(payload.length, 1);
  return Buffer.concat([hdr, payload]);
}

function encodeVarint(n) {
  let v = BigInt(n);
  if (v < 0n) v = (1n << 64n) + v;
  const out = [];
  while (true) {
    const b = Number(v & 0x7fn);
    v >>= 7n;
    if (v > 0n) out.push(b | 0x80);
    else {
      out.push(b);
      return Buffer.from(out);
    }
  }
}

function encodeFieldString(num, text) {
  const b = Buffer.from(text, 'utf8');
  return Buffer.concat([encodeVarint((num << 3) | 2), encodeVarint(b.length), b]);
}

function encodeFieldBytes(num, buf) {
  return Buffer.concat([encodeVarint((num << 3) | 2), encodeVarint(buf.length), buf]);
}

function encodeFieldVarint(num, n) {
  return Buffer.concat([encodeVarint((num << 3) | 0), encodeVarint(n)]);
}

function encodeEchoMsg(text, count = 0) {
  const parts = [];
  if (text.length > 0) parts.push(encodeFieldString(1, text));
  if (count !== 0) parts.push(encodeFieldVarint(2, count));
  return Buffer.concat(parts);
}

function decodeEchoText(lpmBuf) {
  if (lpmBuf.length < 5) return '';
  const flag = lpmBuf.readUInt8(0);
  const len = lpmBuf.readUInt32BE(1);
  let payload = lpmBuf.subarray(5, 5 + len);
  if (flag === 1) payload = zlib.gunzipSync(payload);
  if (payload.length >= 2 && payload[0] === 0x0a) {
    let pos = 1;
    let strLen = 0;
    let shift = 0;
    while (pos < payload.length) {
      const b = payload[pos++];
      strLen |= (b & 0x7f) << shift;
      if ((b & 0x80) === 0) break;
      shift += 7;
    }
    return payload.subarray(pos, pos + strLen).toString('utf8');
  }
  return '';
}

function encodeRpcStatusFixture() {
  const metaEntry = Buffer.concat([encodeFieldString(1, 'k'), encodeFieldString(2, 'v')]);
  const errorInfo = Buffer.concat([
    encodeFieldString(1, 'RATE_LIMIT'),
    encodeFieldString(2, 'api.example'),
    encodeFieldBytes(3, metaEntry),
  ]);
  const any1 = Buffer.concat([
    encodeFieldString(1, 'type.googleapis.com/google.rpc.ErrorInfo'),
    encodeFieldBytes(2, errorInfo),
  ]);

  const duration = Buffer.concat([encodeFieldVarint(1, 2), encodeFieldVarint(2, 500000000)]);
  const retryInfo = encodeFieldBytes(1, duration);
  const any2 = Buffer.concat([
    encodeFieldString(1, 'type.googleapis.com/google.rpc.RetryInfo'),
    encodeFieldBytes(2, retryInfo),
  ]);

  const violation = Buffer.concat([
    encodeFieldString(1, 'user:demo'),
    encodeFieldString(2, 'quota exceeded'),
  ]);
  const quotaFailure = encodeFieldBytes(1, violation);
  const any3 = Buffer.concat([
    encodeFieldString(1, 'type.googleapis.com/google.rpc.QuotaFailure'),
    encodeFieldBytes(2, quotaFailure),
  ]);

  const any4 = Buffer.concat([
    encodeFieldString(1, 'type.googleapis.com/custom.Opaque'),
    encodeFieldBytes(2, Buffer.from([1, 2, 3])),
  ]);

  return Buffer.concat([
    encodeFieldVarint(1, 8),
    encodeFieldString(2, 'quota hit'),
    encodeFieldBytes(3, any1),
    encodeFieldBytes(3, any2),
    encodeFieldBytes(3, any3),
    encodeFieldBytes(3, any4),
  ]);
}

function buildGrpcWebTrailerFrame(trailersObj) {
  const lines = [];
  for (const [k, v] of Object.entries(trailersObj)) {
    lines.push(`${k}: ${v}\r\n`);
  }
  return encodeLpm(Buffer.from(lines.join(''), 'utf8'), false, 0x80);
}

const stats = { requests: 0, connections: 0, last_seen_headers: {} };

function decodeAllLpmFrames(buf) {
  const msgs = [];
  let pos = 0;
  while (pos + 5 <= buf.length) {
    const flag = buf.readUInt8(pos);
    const len = buf.readUInt32BE(pos + 1);
    if (pos + 5 + len > buf.length) break;
    let slice = buf.subarray(pos + 5, pos + 5 + len);
    if (flag === 1) slice = zlib.gunzipSync(slice);
    msgs.push(slice);
    pos += 5 + len;
  }
  return { msgs, rest: buf.subarray(pos) };
}

function handleH2Stream(stream, headers) {
  stats.requests += 1;
  stats.last_seen_headers = { ...headers };
  const path = headers[':path'] || '';
  const caseHeader = headers['x-case'] || path;
  const reqEncoding = headers['grpc-encoding'] || 'identity';

  // Full-duplex streaming & early-response cases must NOT wait for client END_STREAM.
  if (caseHeader === 'refused_stream') {
    stream.on('error', () => {});
    stream.close(http2.constants.NGHTTP2_REFUSED_STREAM);
    return;
  }

  if (caseHeader === 'bidi_early_error') {
    stream.on('error', () => {});
    stream.respond({
      ':status': 200,
      'content-type': 'application/grpc',
      'grpc-status': '7',
      'grpc-message': 'early%20denied',
    }, { endStream: true });
    return;
  }

  if (caseHeader === 'bidi_early_trailers') {
    stream.on('error', () => {});
    stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
    stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0', 'x-early': '1' }));
    stream.end(encodeLpm(encodeEchoMsg('early-reply', 42)));
    return;
  }

  if (caseHeader === 'goaway_drain') {
    stream.on('error', () => {});
    stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
    stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
    try {
      stream.session.goaway(0, stream.id);
    } catch {}
    let buf = Buffer.alloc(0);
    stream.on('data', (c) => {
      buf = Buffer.concat([buf, c]);
    });
    stream.on('end', () => {
      const { msgs } = decodeAllLpmFrames(buf);
      const first = msgs.length > 0 ? decodeEchoText(encodeLpm(msgs[0], false)) : '';
      stream.end(encodeLpm(encodeEchoMsg(`drain:${first}`, msgs.length)));
    });
    return;
  }

  if (caseHeader === 'client_stream' || caseHeader === 'client_stream_zero' || caseHeader === 'client_stream_two' ||
      caseHeader === '/sp.interop.Echo/ClientStream') {
    stream.on('error', () => {});
    let pending = Buffer.alloc(0);
    const items = [];
    stream.on('data', (c) => {
      pending = Buffer.concat([pending, c]);
      const res = decodeAllLpmFrames(pending);
      pending = res.rest;
      for (const m of res.msgs) {
        items.push(decodeEchoText(encodeLpm(m, false)));
      }
    });
    stream.on('end', () => {
      if (stream.destroyed || stream.closed) return;
      const useGzip = headers['x-compress-reply'] === 'gzip';
      const head = { ':status': 200, 'content-type': 'application/grpc' };
      if (useGzip) head['grpc-encoding'] = 'gzip';
      stream.respond(head, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      if (caseHeader === 'client_stream_zero') {
        stream.end();
        return;
      }
      if (caseHeader === 'client_stream_two') {
        stream.write(encodeLpm(encodeEchoMsg('c1', 1)));
        stream.end(encodeLpm(encodeEchoMsg('c2', 2)));
        return;
      }
      const msg = encodeEchoMsg(items.join(','), items.length);
      const payload = useGzip ? zlib.gzipSync(msg) : msg;
      stream.end(encodeLpm(payload, useGzip));
    });
    return;
  }

  if (caseHeader === 'bidi_stream' || caseHeader === 'bidi_burst' || caseHeader === '/sp.interop.Echo/BidiStream') {
    stream.on('error', () => {});
    const useGzip = headers['x-compress-reply'] === 'gzip';
    const head = { ':status': 200, 'content-type': 'application/grpc' };
    if (useGzip) head['grpc-encoding'] = 'gzip';
    stream.respond(head, { waitForTrailers: true });
    stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0', 'x-bidi': 'done' }));
    let pending = Buffer.alloc(0);
    stream.on('data', (c) => {
      if (stream.destroyed || stream.closed) return;
      pending = Buffer.concat([pending, c]);
      const res = decodeAllLpmFrames(pending);
      pending = res.rest;
      for (const m of res.msgs) {
        const text = decodeEchoText(encodeLpm(m, false));
        if (caseHeader === 'bidi_burst') {
          const bigText = 'B'.repeat(4096);
          for (let i = 0; i < 40; ++i) {
            stream.write(encodeLpm(encodeEchoMsg(`${text}#${i}:${bigText}`, i)));
          }
          stream.end();
          return;
        }
        const reply = encodeEchoMsg(`pong:${text}`, m.length);
        const outPayload = useGzip ? zlib.gzipSync(reply) : reply;
        stream.write(encodeLpm(outPayload, useGzip));
      }
    });
    stream.on('end', () => {
      if (!stream.destroyed && !stream.closed && caseHeader !== 'bidi_burst') {
        stream.end();
      }
    });
    return;
  }

  const chunks = [];
  stream.on('data', (chunk) => chunks.push(chunk));
  stream.on('error', () => {});
  stream.on('end', () => {
    if (stream.destroyed || stream.closed) return;
    const body = Buffer.concat(chunks);
    const reqText = decodeEchoText(body);

    if (caseHeader === 'ok_unary' || caseHeader === '/sp.interop.Echo/Unary') {
      const respMsg = encodeEchoMsg(`echo:${reqText}`, reqEncoding === 'gzip' ? 7 : 1);
      const useGzip = headers['x-compress-reply'] === 'gzip';
      const payload = useGzip ? zlib.gzipSync(respMsg) : respMsg;
      const head = { ':status': 200, 'content-type': 'application/grpc' };
      if (useGzip) head['grpc-encoding'] = 'gzip';
      if (headers['x-trace']) head['x-reply-trace'] = headers['x-trace'];
      stream.respond(head, { waitForTrailers: true });
      stream.on('wantTrailers', () => {
        stream.sendTrailers({ 'grpc-status': '0', 'x-trail-tag': 'ok' });
      });
      stream.end(encodeLpm(payload, useGzip));
      return;
    }

    if (caseHeader === 'trailers_only') {
      stream.respond({
        ':status': 200,
        'content-type': 'application/grpc',
        'grpc-status': '7',
        'grpc-message': 'denied%20100%25',
      }, { endStream: true });
      return;
    }

    if (caseHeader === 'data_after_trailers_only') {
      stream.respond({
        ':status': 200,
        'content-type': 'application/grpc',
        'grpc-status': '0',
      });
      stream.end(encodeLpm(encodeEchoMsg('unexpected', 1)));
      return;
    }

    if (caseHeader === 'missing_status') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' });
      stream.end(encodeLpm(encodeEchoMsg('partial', 1)));
      return;
    }

    if (caseHeader === 'short_lpm') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      const partial = Buffer.alloc(7);
      partial.writeUInt8(0, 0);
      partial.writeUInt32BE(20, 1);
      stream.end(partial);
      return;
    }

    if (caseHeader === 'rst_after_head') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' });
      stream.write(encodeLpm(encodeEchoMsg('first', 1)));
      setTimeout(() => {
        try { stream.close(http2.constants.NGHTTP2_INTERNAL_ERROR); } catch {}
      }, 20);
      return;
    }

    if (caseHeader === 'unary_zero_messages') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      stream.end();
      return;
    }

    if (caseHeader === 'unary_two_messages') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      stream.write(encodeLpm(encodeEchoMsg('m1', 1)));
      stream.end(encodeLpm(encodeEchoMsg('m2', 2)));
      return;
    }

    if (caseHeader === 'non_200_429') {
      stream.respond({ ':status': 429, 'content-type': 'text/plain', 'retry-after': '2' });
      stream.end('rate limited');
      return;
    }

    if (caseHeader === 'non_200_503') {
      stream.respond({ ':status': 503, 'content-type': 'text/plain' });
      stream.end('unavailable');
      return;
    }

    if (caseHeader === 'compressed_without_encoding') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      stream.end(encodeLpm(Buffer.from([1, 2, 3]), true));
      return;
    }

    if (caseHeader === 'gzip_bomb') {
      const zeros = Buffer.alloc(1024 * 512, 0);
      const gz = zlib.gzipSync(zeros);
      stream.respond(
        { ':status': 200, 'content-type': 'application/grpc', 'grpc-encoding': 'gzip' },
        { waitForTrailers: true },
      );
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      stream.end(encodeLpm(gz, true));
      return;
    }

    if (caseHeader === 'oversize_frame') {
      const hdr = Buffer.alloc(5);
      hdr.writeUInt8(0, 0);
      hdr.writeUInt32BE(1024 * 1024, 1);
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0' }));
      stream.end(Buffer.concat([hdr, Buffer.alloc(128)]));
      return;
    }

    if (caseHeader === 'oversize_trailers') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0', 'x-pad': 'a'.repeat(512) }));
      stream.end(encodeLpm(encodeEchoMsg('ok', 1)));
      return;
    }

    if (caseHeader === 'error_details_unpadded' || caseHeader === 'error_details_padded') {
      const raw = encodeRpcStatusFixture();
      let b64 = raw.toString('base64');
      if (caseHeader === 'error_details_unpadded') b64 = b64.replace(/=+$/g, '');
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => {
        stream.sendTrailers({
          'grpc-status': '8',
          'grpc-message': 'quota%20hit%21',
          'grpc-status-details-bin': b64,
        });
      });
      stream.end();
      return;
    }

    if (caseHeader === 'server_stream' || caseHeader === '/sp.interop.Echo/ServerStream') {
      const count = Number(headers['x-count'] || '5');
      const delayMs = Number(headers['x-delay-ms'] || '5');
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => stream.sendTrailers({ 'grpc-status': '0', 'x-done': 'yes' }));
      if (headers['x-burst'] === '1') {
        const frames = [];
        for (let i = 0; i < count; ++i) {
          frames.push(encodeLpm(encodeEchoMsg(`${reqText}#${i}`, i + 1)));
        }
        stream.end(Buffer.concat(frames));
        return;
      }
      let i = 0;
      const timer = setInterval(() => {
        if (stream.destroyed || stream.closed) {
          clearInterval(timer);
          return;
        }
        if (i < count) {
          stream.write(encodeLpm(encodeEchoMsg(`${reqText}#${i}`, i + 1)));
          i += 1;
        } else {
          clearInterval(timer);
          stream.end();
        }
      }, delayMs);
      stream.on('close', () => clearInterval(timer));
      return;
    }

    if (caseHeader === 'stall_forever') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' });
      return;
    }

    if (caseHeader === 'grpc_web') {
      const msgFrame = encodeLpm(encodeEchoMsg(`web:${reqText}`, 9));
      const trFrame = buildGrpcWebTrailerFrame({ 'grpc-status': '0', 'x-web': '1' });
      stream.respond({ ':status': 200, 'content-type': 'application/grpc-web' });
      stream.end(Buffer.concat([msgFrame, trFrame]));
      return;
    }

    if (caseHeader === 'grpc_web_gz_trailers') {
      const gzMsg = zlib.gzipSync(encodeEchoMsg(`web-gz:${reqText}`, 11));
      const gzTr = zlib.gzipSync(Buffer.from('grpc-status: 0\r\nx-web-gz: 1\r\n', 'utf8'));
      const msgFrame = encodeLpm(gzMsg, true, 0x01);
      const trFrame = encodeLpm(gzTr, true, 0x81);
      stream.respond({ ':status': 200, 'content-type': 'application/grpc-web', 'grpc-encoding': 'gzip' });
      stream.end(Buffer.concat([msgFrame, trFrame]));
      return;
    }

    if (caseHeader === 'grpc_web_text') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc-web-text' });
      stream.end('');
      return;
    }

    stream.respond({
      ':status': 200,
      'content-type': 'application/grpc',
      'grpc-status': '12',
      'grpc-message': 'unknown case',
    }, { endStream: true });
  });
}

const h2c = http2.createServer();
h2c.on('session', () => { stats.connections += 1; });
h2c.on('stream', handleH2Stream);
h2c.on('sessionError', () => {});

const creds = makeCert();
const h2s = http2.createSecureServer({ key: creds.key, cert: creds.cert, allowHTTP1: false });
h2s.on('session', () => { stats.connections += 1; });
h2s.on('stream', handleH2Stream);
h2s.on('sessionError', () => {});

const h1 = http.createServer((req, res) => {
  stats.requests += 1;
  const chunks = [];
  req.on('data', (c) => chunks.push(c));
  req.on('end', () => {
    const body = Buffer.concat(chunks);
    const ct = req.headers['content-type'] || '';
    if (ct.startsWith('application/grpc-web')) {
      const text = decodeEchoText(body);
      const msgFrame = encodeLpm(encodeEchoMsg(`web-h1:${text}`, 4));
      const trFrame = buildGrpcWebTrailerFrame({ 'grpc-status': '0' });
      res.writeHead(200, { 'content-type': 'application/grpc-web' });
      res.end(Buffer.concat([msgFrame, trFrame]));
      return;
    }
    res.writeHead(200, { 'content-type': 'application/grpc', 'grpc-status': '0' });
    res.end(encodeLpm(encodeEchoMsg('h1-native', 1)));
  });
});

const h1s = https.createServer(
  { key: creds.key, cert: creds.cert, ALPNProtocols: ['http/1.1'] },
  (req, res) => {
    stats.requests += 1;
    res.writeHead(200, { 'content-type': 'application/grpc', 'grpc-status': '0' });
    res.end(encodeLpm(encodeEchoMsg('tls-h1-native', 1)));
  },
);

await new Promise((resolve) => h2c.listen(0, '127.0.0.1', resolve));
await new Promise((resolve) => h2s.listen(0, '127.0.0.1', resolve));
await new Promise((resolve) => h1.listen(0, '127.0.0.1', resolve));
await new Promise((resolve) => h1s.listen(0, '127.0.0.1', resolve));

const infoObj = {
  port: h2c.address().port,
  tls_port: h2s.address().port,
  h1_port: h1.address().port,
  tls_h1_port: h1s.address().port,
  ca: creds.caPath,
};

process.stdout.write(JSON.stringify(infoObj) + '\n');

const rl = createInterface({ input: process.stdin });
rl.on('line', (line) => {
  if (!line.trim()) return;
  try {
    const cmd = JSON.parse(line);
    if (cmd.stats) process.stdout.write(JSON.stringify(stats) + '\n');
    else if (cmd.info) process.stdout.write(JSON.stringify(infoObj) + '\n');
    else process.stdout.write('{"ok":true}\n');
  } catch {
    process.stdout.write('{"error":"bad"}\n');
  }
});
rl.on('close', () => {
  h2c.close();
  h2s.close();
  h1.close();
  h1s.close();
  process.exit(0);
});

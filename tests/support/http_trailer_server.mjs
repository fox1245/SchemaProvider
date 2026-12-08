// Model-free HTTP/2 peer for tests/http_trailer_test.cpp (h2c and HTTPS with ephemeral test CA).
// stdout line 1: {"port":P,"tls_port":T,"ca":"<path>"}; stdin commands: {"stats":true} -> JSON stats.
import http2 from 'node:http2';
import { mkdtempSync, rmSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { tmpdir } from 'node:os';
import { createInterface } from 'node:readline';

let directory;
function cleanup() {
  if (directory !== undefined) rmSync(directory, { recursive: true, force: true });
  directory = undefined;
}
process.on('exit', cleanup);

function makeCert() {
  directory = mkdtempSync(join(tmpdir(), 'sp-trailer-'));
  const openssl = process.env.SP_OPENSSL || 'openssl';
  const extPath = join(directory, 'ext.cnf');
  writeFileSync(extPath, 'subjectAltName=IP:127.0.0.1,DNS:localhost\n');
  const run = (...args) => {
    const res = spawnSync(openssl, args, { cwd: directory, stdio: ['ignore', 'pipe', 'pipe'], timeout: 10000 });
    if (res.error || res.status !== 0) throw new Error(`openssl ${args[0]} failed`);
  };
  run('req', '-x509', '-newkey', 'rsa:2048', '-keyout', 'key.pem', '-out', 'cert.pem',
      '-days', '2', '-nodes', '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1,DNS:localhost');
  return {
    key: readFileSync(join(directory, 'key.pem')),
    cert: readFileSync(join(directory, 'cert.pem')),
    caPath: join(directory, 'cert.pem'),
  };
}

const stats = { requests: 0 };
function handleStream(stream, headers) {
  stream.on('error', () => {});
  stats.requests += 1;
  const path = headers[':path'] || '/';
  stream.resume();
  stream.on('end', () => {
    if (stream.destroyed || stream.closed) return;
    if (path === '/trailers') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => {
        stream.sendTrailers({
          'grpc-status': '0',
          'grpc-message': 'ok',
          'x-trace': ['alpha', 'beta'],
        });
      });
      stream.end('payload');
    } else if (path === '/trailers-only') {
      stream.respond({
        ':status': 200,
        'content-type': 'application/grpc',
        'grpc-status': '3',
        'grpc-message': 'bad%20arg',
      }, { endStream: true });
    } else if (path === '/no-trailers') {
      stream.respond({ ':status': 200, 'content-type': 'text/plain' });
      stream.end('plain');
    } else if (path === '/big-trailers') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.on('wantTrailers', () => {
        stream.sendTrailers({
          'grpc-status': '0',
          'x-pad': 'a'.repeat(512),
        });
      });
      stream.end('ok');
    } else if (path === '/rst-before-trailers') {
      stream.respond({ ':status': 200, 'content-type': 'application/grpc' }, { waitForTrailers: true });
      stream.write('partial');
      setTimeout(() => {
        if (!stream.destroyed) stream.close(http2.constants.NGHTTP2_CANCEL);
      }, 20);
    } else {
      stream.respond({ ':status': 404 }, { endStream: true });
    }
  });
}

const h2c = http2.createServer();
h2c.on('stream', handleStream);
h2c.on('sessionError', () => {});

const creds = makeCert();
const h2s = http2.createSecureServer({ key: creds.key, cert: creds.cert });
h2s.on('stream', handleStream);
h2s.on('sessionError', () => {});

await new Promise((resolve) => h2c.listen(0, '127.0.0.1', resolve));
await new Promise((resolve) => h2s.listen(0, '127.0.0.1', resolve));

process.stdout.write(JSON.stringify({
  port: h2c.address().port,
  tls_port: h2s.address().port,
  ca: creds.caPath,
}) + '\n');

const rl = createInterface({ input: process.stdin });
rl.on('line', (line) => {
  if (!line.trim()) return;
  try {
    const cmd = JSON.parse(line);
    if (cmd.stats) process.stdout.write(JSON.stringify(stats) + '\n');
    else if (cmd.info) process.stdout.write(JSON.stringify({ tls_port: h2s.address().port, ca: creds.caPath }) + '\n');
    else process.stdout.write('{"ok":true}\n');
  } catch {
    process.stdout.write('{"error":"bad"}\n');
  }
});
rl.on('close', () => {
  h2c.close();
  h2s.close();
  process.exit(0);
});

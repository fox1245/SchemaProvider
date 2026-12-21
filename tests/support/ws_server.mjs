// Model-free WebSocket peer for tests/ws_transport_test.cpp: a hand-written RFC 6455 server with one
// scripted behaviour per request path, over TCP and over TLS with an ephemeral test CA.
// stdout line 1: {"port":P,"tls_port":T,"ca":"<path>"}; then one JSON reply per stdin command:
//   {"stats":true} -> what the server observed from clients (close codes, pongs, unmasked frames);
//   {"release":true} -> the sessions on /hold-reading get a Ping and are read from again.
//   {"info":true}  -> {"tls_port":T,"ca":"<path>"} (tls_port 0 when openssl is unavailable).
import net from 'node:net';
import tls from 'node:tls';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { tmpdir } from 'node:os';
import { createInterface } from 'node:readline';

const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const stats = { handshakes: 0, closes: [], pongs: [], unmasked: 0, messages: 0, realtime: [], formats: [], held: [] };
// /hold-reading reads nothing after the handshake until {"release":true}, then records the frames it receives, in
// arrival order, in stats.held (`text:<bytes>`, `binary:<bytes>`, `pong:<payload>`, `close:<code>`).
const holding = new Set();
// A realtime session in the shape of OpenAI Realtime (`/v1/realtime`, and every path under `/realtime/`): the types of
// the client events, in arrival order, are in stats.realtime, and the audio format types of a `session.update` in
// stats.formats (`input:<type>`, `output:<type>`); `response.create` answers with a turn and its usage; a text item
// whose text is `flood` answers with eight 64 KiB audio deltas, and `flood-text` with eight 64 KiB text deltas
// (`flood-text:<n>` with n of them).
// `/realtime/close/<code>/<reason>` closes the session with that code and reason after `session.created`.
// `/realtime/google` speaks the shape of Google Live instead: a `setup` is answered with `setupComplete`, and when the
// model is `tool-then-close` also with a tool call, before the session is closed.
const PCM = Buffer.alloc(1024, 3).toString('base64');
function realtimeAnswers(event) {
  if (event.type === 'response.create') return [
    { type: 'response.created', response: { id: 'resp-1', status: 'in_progress' } },
    { type: 'response.output_audio.delta', response_id: 'resp-1', delta: PCM },
    { type: 'response.done', response: { id: 'resp-1', status: 'completed', usage: { input_tokens: 10, output_tokens: 5, total_tokens: 15 } } }];
  if (event.type === 'conversation.item.create' && event.item?.content?.[0]?.text === 'flood')
    return Array.from({ length: 8 }, () => ({ type: 'response.output_audio.delta', response_id: 'resp-2', delta: Buffer.alloc(65536, 5).toString('base64') }));
  const text = event.type === 'conversation.item.create' ? event.item?.content?.[0]?.text : undefined;
  const flooding = typeof text === 'string' ? /^flood-text(?::(\d+))?$/.exec(text) : null;
  if (flooding)
    return Array.from({ length: flooding[1] === undefined ? 8 : Number(flooding[1]) }, () => ({ type: 'response.output_text.delta', response_id: 'resp-3', delta: 'x'.repeat(65536) }));
  return [];
}
const isRealtime = path =>
  path === '/v1/realtime' || path === '/v1beta/interactions/live' || path === '/v1/live/sessions' ||
  /^\/v1\/live\/sessions\/[^/]+\/(attach|fork)$/.test(path) || path.startsWith('/realtime/');
const isResponsesWs = path => path === '/v1/responses' || path.startsWith('/responses_ws/close/');
const sockets = new Set();
let directory;

function cleanup() {
  if (directory !== undefined) rmSync(directory, { recursive: true, force: true });
  directory = undefined;
}
process.on('exit', cleanup);

function frame(opcode, payload, { fin = true, mask = false } = {}) {
  const body = Buffer.isBuffer(payload) ? payload : Buffer.from(payload);
  const head = [((fin ? 0x80 : 0) | opcode)];
  const masked = mask ? 0x80 : 0;
  if (body.length < 126) head.push(masked | body.length);
  else if (body.length <= 0xffff) head.push(masked | 126, body.length >> 8, body.length & 0xff);
  else {
    head.push(masked | 127, 0, 0, 0, 0);
    head.push((body.length >>> 24) & 0xff, (body.length >>> 16) & 0xff, (body.length >>> 8) & 0xff, body.length & 0xff);
  }
  if (!mask) return Buffer.concat([Buffer.from(head), body]);
  const key = Buffer.from([1, 2, 3, 4]);
  const out = Buffer.from(body);
  for (let i = 0; i < out.length; ++i) out[i] ^= key[i % 4];
  return Buffer.concat([Buffer.from(head), key, out]);
}
const closeFrame = (code, reason = '') => {
  if (code === undefined) return frame(8, Buffer.alloc(0));
  const body = Buffer.alloc(2 + Buffer.byteLength(reason));
  body.writeUInt16BE(code, 0);
  body.write(reason, 2);
  return frame(8, body);
};

// Parses client frames; calls onFrame(opcode, fin, payload).
function reader(onFrame) {
  let buffered = Buffer.alloc(0);
  return chunk => {
    buffered = Buffer.concat([buffered, chunk]);
    for (;;) {
      if (buffered.length < 2) return;
      const fin = (buffered[0] & 0x80) !== 0;
      const opcode = buffered[0] & 0x0f;
      const masked = (buffered[1] & 0x80) !== 0;
      let length = buffered[1] & 0x7f;
      let offset = 2;
      if (length === 126) {
        if (buffered.length < 4) return;
        length = buffered.readUInt16BE(2);
        offset = 4;
      } else if (length === 127) {
        if (buffered.length < 10) return;
        length = Number(buffered.readBigUInt64BE(2));
        offset = 10;
      }
      const keyBytes = masked ? 4 : 0;
      if (buffered.length < offset + keyBytes + length) return;
      const key = buffered.subarray(offset, offset + keyBytes);
      const payload = Buffer.from(buffered.subarray(offset + keyBytes, offset + keyBytes + length));
      if (masked) for (let i = 0; i < payload.length; ++i) payload[i] ^= key[i % 4];
      else stats.unmasked += 1;
      buffered = buffered.subarray(offset + keyBytes + length);
      onFrame(opcode, fin, payload);
    }
  };
}

function handle(socket) {
  sockets.add(socket);
  socket.on('error', () => {});
  socket.once('close', () => sockets.delete(socket));
  let head = Buffer.alloc(0);
  const onHead = chunk => {
    head = Buffer.concat([head, chunk]);
    const end = head.indexOf('\r\n\r\n');
    if (end < 0) return;
    socket.off('data', onHead);
    const rest = head.subarray(end + 4);
    const lines = head.subarray(0, end).toString('latin1').split('\r\n');
    const target = lines[0].split(' ')[1] || '/';
    const headers = {};
    // How many times the handshake names each header the client owns.
    const owned = {};
    for (const line of lines.slice(1)) {
      const colon = line.indexOf(':');
      if (colon <= 0) continue;
      const name = line.slice(0, colon).trim().toLowerCase();
      headers[name] = line.slice(colon + 1).trim();
      if (name === 'upgrade' || name === 'connection' || name.startsWith('sec-websocket-')) owned[name] = (owned[name] || 0) + 1;
    }
    upgrade(socket, target, headers, rest, owned);
  };
  socket.on('data', onHead);
}

function upgrade(socket, target, headers, rest, owned) {
  const path = target.split('?')[0];
  if (path === '/hold-handshake') return;
  if (path === '/reject') {
    socket.end('HTTP/1.1 401 Unauthorized\r\nContent-Type: text/plain\r\nContent-Length: 6\r\nConnection: close\r\n\r\ndenied');
    return;
  }
  // /reject/<status> refuses the handshake with that status.
  const refusal = /^\/reject\/(\d{3})$/.exec(path);
  if (refusal) {
    socket.end(`HTTP/1.1 ${refusal[1]} Refused\r\nContent-Type: text/plain\r\nContent-Length: 6\r\nConnection: close\r\n\r\ndenied`);
    return;
  }
  const key = headers['sec-websocket-key'] || '';
  const accept = path === '/bad-accept' ? 'AAAAAAAAAAAAAAAAAAAAAAAAAAA=' : createHash('sha1').update(key + GUID).digest('base64');
  stats.handshakes += 1;
  let response = `HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`;
  const write = data => { if (!socket.destroyed) socket.write(data); };
  if (path === '/early') {
    socket.write(Buffer.concat([Buffer.from(response, 'latin1'), frame(1, 'early')]));
  } else socket.write(response);

  let sentClose = false;
  let heldSteer = null;
  let wsSeq = 0;
  const sendClose = (code, reason) => {
    if (sentClose) return;
    sentClose = true;
    write(closeFrame(code, reason));
  };
  const onFrame = (opcode, fin, payload) => {
    if (path === '/hold-reading')
      stats.held.push(opcode === 8 ? `close:${payload.length >= 2 ? payload.readUInt16BE(0) : 0}`
        : opcode === 10 ? `pong:${payload}` : opcode === 9 ? 'ping' : `${opcode === 1 ? 'text' : 'binary'}:${payload.length}`);
    if (opcode === 8) {
      const code = payload.length >= 2 ? payload.readUInt16BE(0) : 0;
      stats.closes.push(code);
      if (path === '/ignore-close') return;
      if (!sentClose) sendClose(payload.length >= 2 ? code : undefined, '');
      socket.end();
      return;
    }
    if (opcode === 10) {
      const text = payload.toString();
      stats.pongs.push(text);
      if (path === '/ping') write(frame(1, `pong:${text}`));
      return;
    }
    if (opcode === 9) return;
    stats.messages += 1;
    if (path === '/hold-reading') return;
    if (isResponsesWs(path)) {
      const event = JSON.parse(payload.toString());
      const tag = event.stream_id !== undefined ? { stream_id: event.stream_id } : {};
      const emitWs = obj => write(frame(1, JSON.stringify({ ...obj, ...tag })));
      if (event.type === 'content_part_buffer.create') {
        emitWs({ type: 'content_part_buffer.created', buffer_id: event.buffer_id || 'buf_server_1', content: event.content, expires_at: 1800000300 });
        return;
      }
      if (event.type === 'content_part_buffer.append') {
        const bytes = event.data ? Buffer.from(event.data, 'base64').length : 0;
        emitWs({ type: 'content_part_buffer.appended', buffer_id: event.buffer_id, expires_at: 1800000600, bytes });
        return;
      }
      if (event.type === 'content_part_buffer.delete') {
        emitWs({ type: 'content_part_buffer.deleted', buffer_id: event.buffer_id });
        return;
      }
      if (event.type === 'response.steer') {
        if (heldSteer && heldSteer.id === event.previous_response_id) {
          const { model, streamId } = heldSteer;
          const steerTag = streamId !== undefined ? { stream_id: streamId } : {};
          const emitSteer = obj => write(frame(1, JSON.stringify({ ...obj, ...steerTag })));
          heldSteer = null;
          emitSteer({ type: 'response.steer.accepted', sequence_number: wsSeq++, steer: { id: 'steer_1', previous_response_id: event.previous_response_id } });
          emitSteer({
            type: 'response.incomplete',
            sequence_number: wsSeq++,
            response: {
              id: event.previous_response_id, object: 'response', model, created_at: 1700000000,
              status: 'incomplete', incomplete_details: { reason: 'steered' }, output: [],
              usage: { input_tokens: 4, output_tokens: 1, total_tokens: 5 }
            }
          });
          const nextId = 'resp_ws_steered_2';
          emitSteer({
            type: 'response.created', sequence_number: wsSeq++,
            response: { id: nextId, object: 'response', model, created_at: 1700000001, status: 'in_progress', output: [] }
          });
          emitSteer({
            type: 'response.output_item.added', sequence_number: wsSeq++, output_index: 0,
            item: { id: 'msg_s2', type: 'message', role: 'assistant', status: 'in_progress', content: [] }
          });
          emitSteer({
            type: 'response.content_part.added', sequence_number: wsSeq++, output_index: 0, item_id: 'msg_s2', content_index: 0,
            part: { type: 'output_text', text: '', annotations: [] }
          });
          emitSteer({
            type: 'response.output_text.delta', sequence_number: wsSeq++, output_index: 0, item_id: 'msg_s2', content_index: 0,
            delta: 'steered-ok'
          });
          emitSteer({
            type: 'response.output_text.done', sequence_number: wsSeq++, output_index: 0, item_id: 'msg_s2', content_index: 0,
            text: 'steered-ok'
          });
          emitSteer({
            type: 'response.content_part.done', sequence_number: wsSeq++, output_index: 0, item_id: 'msg_s2', content_index: 0,
            part: { type: 'output_text', text: 'steered-ok', annotations: [] }
          });
          emitSteer({
            type: 'response.output_item.done', sequence_number: wsSeq++, output_index: 0,
            item: { id: 'msg_s2', type: 'message', role: 'assistant', status: 'completed', content: [{ type: 'output_text', text: 'steered-ok', annotations: [] }] }
          });
          emitSteer({
            type: 'response.completed', sequence_number: wsSeq++,
            response: {
              id: nextId, object: 'response', model, created_at: 1700000001, status: 'completed',
              output: [{ id: 'msg_s2', type: 'message', role: 'assistant', status: 'completed', content: [{ type: 'output_text', text: 'steered-ok', annotations: [] }] }],
              usage: { input_tokens: 6, output_tokens: 3, total_tokens: 9 }
            }
          });
        } else {
          emitWs({ type: 'response.steer.failed', sequence_number: wsSeq++, previous_response_id: event.previous_response_id || '', error: { code: 'not_steerable', message: 'no held response' } });
        }
        return;
      }
      if (event.type === 'response.create') {
        const model = event.model || 'gpt-5-nano';
        if (model === 'trigger-error') {
          emitWs({ type: 'error', status: 400, error: { type: 'invalid_request_error', code: 'bad_req', message: 'synthetic error', param: 'model' } });
          return;
        }
        const id = event.stream_id ? `resp_${event.stream_id}` : `resp_ws_${wsSeq + 1}`;
        const itemId = `msg_${id}`;
        if (model === 'flood-ws') {
          emitWs({ type: 'response.created', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'in_progress', output: [] } });
          emitWs({ type: 'response.output_item.added', sequence_number: wsSeq++, output_index: 0, item: { id: itemId, type: 'message', role: 'assistant', status: 'in_progress', content: [] } });
          emitWs({ type: 'response.content_part.added', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, part: { type: 'output_text', text: '', annotations: [] } });
          const big = 'z'.repeat(65536);
          for (let i = 0; i < 8; ++i)
            emitWs({ type: 'response.output_text.delta', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, delta: big });
          return;
        }
        if (model === 'hold-steer') {
          heldSteer = { id, model, streamId: event.stream_id };
          emitWs({ type: 'response.created', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'in_progress', output: [] } });
          return;
        }
        if (event.generate === false) {
          emitWs({ type: 'response.created', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'in_progress', output: [] } });
          emitWs({ type: 'response.completed', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'completed', output: [], usage: { input_tokens: 3, output_tokens: 0, total_tokens: 3 } } });
          return;
        }
        const replyText = event.stream_id ? `ok-${event.stream_id}` : 'ws-ok';
        emitWs({ type: 'response.created', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'in_progress', output: [] } });
        emitWs({ type: 'response.output_item.added', sequence_number: wsSeq++, output_index: 0, item: { id: itemId, type: 'message', role: 'assistant', status: 'in_progress', content: [] } });
        emitWs({ type: 'response.content_part.added', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, part: { type: 'output_text', text: '', annotations: [] } });
        emitWs({ type: 'response.output_text.delta', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, delta: replyText });
        emitWs({ type: 'response.output_text.done', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, text: replyText });
        emitWs({ type: 'response.content_part.done', sequence_number: wsSeq++, output_index: 0, item_id: itemId, content_index: 0, part: { type: 'output_text', text: replyText, annotations: [] } });
        emitWs({ type: 'response.output_item.done', sequence_number: wsSeq++, output_index: 0, item: { id: itemId, type: 'message', role: 'assistant', status: 'completed', content: [{ type: 'output_text', text: replyText, annotations: [] }] } });
        emitWs({ type: 'response.completed', sequence_number: wsSeq++, response: { id, object: 'response', model, created_at: 1700000000, status: 'completed', output: [{ id: itemId, type: 'message', role: 'assistant', status: 'completed', content: [{ type: 'output_text', text: replyText, annotations: [] }] }], usage: { input_tokens: 5, output_tokens: 2, total_tokens: 7 } } });
        return;
      }
      return;
    }
    if (isRealtime(path)) {
      const event = JSON.parse(payload.toString());
      if (event.event_type) {
        stats.realtime.push(event.event_type);
        if (event.event_type === 'interaction.create' || event.event_type === 'interaction.connect') {
          write(frame(1, JSON.stringify({ event_type: event.event_type === 'interaction.create' ? 'interaction.created' : 'interaction.connected', interaction_id: 'int-local-1' })));
          if (path === '/realtime/live-reconnect') {
            write(frame(1, JSON.stringify({ event_type: 'interaction.requires_reconnection', interaction_id: 'int-local-1', continuation_token: 'cont-local-1' })));
            sendClose(1000, 'reconnect');
          }
        } else if (event.event_type === 'input') {
          const text = event.content?.[0]?.text;
          if (text === 'bill') {
            write(frame(1, JSON.stringify({
              events: [
                { event_type: 'output.audio.start', stream_id: 'spk', mime_type: 'audio/pcm;rate=24000' },
                { event_type: 'output.audio.append', stream_id: 'spk', data: PCM },
                { event_type: 'output.audio.stop', stream_id: 'spk' },
                { event_type: 'output.transcript.start', transcript_id: 't1', source: 'model', stream_id: 'spk' },
                { event_type: 'output.transcript.delta', transcript_id: 't1', text: 'hello back', transcription_type: 'final' },
                { event_type: 'output.transcript.stop', transcript_id: 't1' },
                { event_type: 'interaction.status_update', interaction_id: 'int-local-1', status: 'in_progress', usage: { total_audio_seconds: 5 } }
              ]
            })));
          }
        } else if (event.event_type === 'world_setup') {
          if (event.world_prompt?.text === 'flood-video') {
            const bigFrame = Buffer.alloc(65536, 9).toString('base64');
            for (let i = 0; i < 8; ++i)
              write(frame(1, JSON.stringify({ event_type: 'step.delta', index: 0, delta: { type: 'video', mime_type: 'image/jpeg', data: bigFrame } })));
          } else {
            const jpegFrame = Buffer.from([0xff, 0xd8, 0xff, 0xd9]).toString('base64');
            write(frame(1, JSON.stringify({
              events: [
                { event_type: 'step.start', index: 0, step: { type: 'model_output' } },
                { event_type: 'step.delta', event_id: 'gv1', index: 0, delta: { type: 'video', mime_type: 'image/jpeg', resolution: 'medium', data: jpegFrame } },
                { event_type: 'step.delta', event_id: 'ga1', index: 0, delta: { type: 'audio', mime_type: 'audio/l16', sample_rate: 48000, channels: 2, data: PCM } },
                { event_type: 'step.stop', event_id: 'gs0', index: 0, usage: { total_input_tokens: 40, total_output_tokens: 960, output_tokens_by_modality: [{ modality: 'video', tokens: 960 }] } }
              ]
            })));
          }
        } else if (event.event_type === 'user_action' && event.action === 'key_down' && event.input === 'key_w') {
          const jpegFrame = Buffer.from([0xff, 0xd8, 0xff, 0xd9]).toString('base64');
          write(frame(1, JSON.stringify({
            event_type: 'step.delta', event_id: 'gv2', index: 1,
            delta: { type: 'video', mime_type: 'image/jpeg', data: jpegFrame },
            metadata: { total_usage: { total_input_tokens: 50, total_output_tokens: 1920, output_tokens_by_modality: [{ modality: 'video', tokens: 1920 }] } }
          })));
        } else if (event.event_type === 'interaction.complete') {
          write(frame(1, JSON.stringify({ event_type: 'interaction.completed', status: 'completed', usage: { total_audio_seconds: 6 } })));
          sendClose(1000, 'done');
        }
        return;
      }
      if (path === '/v1/live/sessions' || /^\/v1\/live\/sessions\/[^/]+\/(attach|fork)$/.test(path)) {
        stats.realtime.push(event.type ?? 'unknown');
        if (event.type === 'session.start') {
          write(frame(1, JSON.stringify({
            type: 'session.started',
            event_id: 'ev_start_1',
            session: { id: 'live_local_1', model: event.session?.model || 'gpt-live-1.2', status: 'active', expires_at: 1800000000 }
          })));
        } else if (event.type === 'session.input_audio.append') {
          write(frame(1, JSON.stringify({ type: 'session.input_transcript.delta', event_id: 'ev_tr_in', delta: 'hi', start_ms: 0, end_ms: 500 })));
          write(frame(1, JSON.stringify({ type: 'session.output_audio.delta', delta: PCM })));
          write(frame(1, JSON.stringify({ type: 'session.output_transcript.delta', event_id: 'ev_tr_out', delta: 'hello', start_ms: 500, end_ms: 1000 })));
          write(frame(1, JSON.stringify({ type: 'session.usage.updated', event_id: 'ev_u1', usage: { seconds: 5 } })));
        } else if (event.type === 'session.commentary.append') {
          write(frame(1, JSON.stringify({ type: 'session.commentary.appended', event_id: 'ev_cm_1', client_event_id: event.event_id || null, start_ms: 1000, end_ms: 1000 })));
        } else if (event.type === 'transport.dtmf.send') {
          write(frame(1, JSON.stringify({ type: 'transport.dtmf.sent', event_id: 'ev_dtmf_1', client_event_id: event.event_id || null, event: event.event })));
        } else if (event.type === 'session.close') {
          write(frame(1, JSON.stringify({
            type: 'session.closed',
            event_id: 'ev_close_1',
            reason: 'close_requested',
            session: { id: 'live_local_1', model: 'gpt-live-1.2', status: 'active', expires_at: 1800000000 },
            usage: { seconds: 6 }
          })));
          sendClose(1000, 'done');
        }
        return;
      }
      stats.realtime.push(event.type ?? (event.setup ? 'setup' : 'unknown'));
      const audio = event.session?.audio;
      if (audio?.input?.format) stats.formats.push(`input:${audio.input.format.type}`);
      if (audio?.output?.format) stats.formats.push(`output:${audio.output.format.type}`);
      if (event.setup) {
        write(frame(1, JSON.stringify({ setupComplete: {} })));
        if (event.setup.model === 'models/tool-then-close') {
          write(frame(1, JSON.stringify({ toolCall: { functionCalls: [{ id: 'call-g', name: 'get_weather', args: { city: 'Seoul' } }] } })));
          sendClose(1000, 'done');
        }
      }
      for (const answer of realtimeAnswers(event)) write(frame(1, JSON.stringify(answer)));
      return;
    }
    if (path === '/fragmented') {
      write(frame(1, 'Hel', { fin: false }));
      write(frame(9, 'p'));
      write(frame(0, 'lo'));
    } else if (path === '/big') {
      write(frame(2, Buffer.alloc(2 * 1024 * 1024, 7)));
    } else if (path === '/masked') {
      write(frame(1, 'masked', { mask: true }));
    } else {
      write(frame(opcode, payload));
    }
  };
  const feed = reader(onFrame);
  socket.on('data', feed);
  if (rest.length) feed(rest);
  if (path === '/hold-reading') {
    socket.pause();
    holding.add(socket);
    socket.once('close', () => holding.delete(socket));
  }

  const closing = /^\/realtime\/close\/(\d+)\/(.*)$/.exec(path);
  const wsClosing = /^\/responses_ws\/close\/(\d+)\/(.*)$/.exec(path);
  if (wsClosing) {
    sendClose(Number(wsClosing[1]), decodeURIComponent(wsClosing[2]));
  } else if (isRealtime(path)) {
    const isOpenAILive = path === '/v1/live/sessions' || /^\/v1\/live\/sessions\/[^/]+\/(attach|fork)$/.test(path);
    if (!path.startsWith('/realtime/google') && path !== '/v1beta/interactions/live' && path !== '/realtime/live-reconnect' && !isOpenAILive)
      write(frame(1, JSON.stringify({ type: 'session.created', session: { id: 'sess-local' } })));
    if (/^\/v1\/live\/sessions\/[^/]+\/attach$/.test(path)) {
      write(frame(1, JSON.stringify({ type: 'session.paused', event_id: 'ev_p1' })));
      write(frame(1, JSON.stringify({ type: 'session.resumed', event_id: 'ev_r1' })));
      write(frame(1, JSON.stringify({ type: 'session.input_audio.append', audio: PCM })));
    }
    if (closing) sendClose(Number(closing[1]), decodeURIComponent(closing[2]));
  } else if (path === '/headers') {
    write(frame(1, JSON.stringify({ target, authorization: headers.authorization || '', test: headers['x-test'] || '', host: headers.host || '', owned })));
  } else if (path === '/ping') {
    write(frame(9, 'probe'));
  } else if (path === '/server-close') {
    sendClose(4001, 'bye');
  } else if (path === '/server-close-nostatus') {
    sendClose(undefined, '');
  } else if (path === '/drop') {
    write(frame(1, 'bye'));
    setTimeout(() => socket.destroy(), 50);
  }
}

function openssl(...args) {
  const result = spawnSync(process.env.SP_OPENSSL || 'openssl', args, { cwd: directory, stdio: 'ignore', timeout: 10_000 });
  if (result.error || result.status !== 0) throw new Error(`openssl ${args[0]} failed`);
}

async function listen(server) {
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  return server.address().port;
}

async function start() {
  const plain = net.createServer(handle);
  plain.on('error', () => process.exit(1));
  const port = await listen(plain);
  let tlsPort = 0;
  let ca = '';
  try {
    // TLS is skipped (tls_port 0) where openssl is unavailable; the TCP cases still run.
    directory = mkdtempSync(join(tmpdir(), 'schemaprovider-ws-'));
    writeFileSync(join(directory, 'leaf.ext'),
      'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n' +
      'extendedKeyUsage=serverAuth\nsubjectAltName=DNS:localhost,IP:127.0.0.1\n', { mode: 0o600 });
    openssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-keyout', 'ca.key', '-out', 'ca.pem',
      '-days', '2', '-subj', '/CN=SchemaProvider ephemeral WebSocket CA',
      '-addext', 'basicConstraints=critical,CA:TRUE', '-addext', 'keyUsage=critical,keyCertSign,cRLSign');
    openssl('req', '-new', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-keyout', 'leaf.key', '-out', 'leaf.csr',
      '-subj', '/CN=localhost');
    openssl('x509', '-req', '-in', 'leaf.csr', '-CA', 'ca.pem', '-CAkey', 'ca.key', '-set_serial', '1',
      '-out', 'leaf.pem', '-days', '2', '-sha256', '-extfile', 'leaf.ext');
    const secure = tls.createServer({
      key: readFileSync(join(directory, 'leaf.key')),
      cert: readFileSync(join(directory, 'leaf.pem')),
      ALPNProtocols: ['http/1.1'],
    }, handle);
    secure.on('tlsClientError', () => {});
    tlsPort = await listen(secure);
    ca = join(directory, 'ca.pem');
  } catch {
    tlsPort = 0;
  }
  process.stdout.write(JSON.stringify({ port, tls_port: tlsPort, ca }) + '\n');
  const input = createInterface({ input: process.stdin });
  input.on('line', line => {
    let command;
    try { command = JSON.parse(line); } catch { process.stdout.write('{"error":"bad command"}\n'); return; }
    if (command.stats) process.stdout.write(JSON.stringify(stats) + '\n');
    else if (command.info) process.stdout.write(JSON.stringify({ tls_port: tlsPort, ca }) + '\n');
    else if (command.release) {
      const released = holding.size;
      for (const socket of holding) {
        // The Ping is answered behind whatever the client still has queued.
        if (!socket.destroyed) socket.write(frame(9, 'held'));
        socket.resume();
      }
      holding.clear();
      process.stdout.write(JSON.stringify({ released }) + '\n');
    }
    else process.stdout.write('{"error":"unknown command"}\n');
  });
  input.on('close', () => {
    for (const socket of sockets) socket.destroy();
    process.exit(0);
  });
}

start().catch(() => process.exit(1));

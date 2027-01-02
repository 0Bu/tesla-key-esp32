// Protocol, stream-demultiplexer, and client unit tests for docs/improv-serial.mjs.
import assert from "node:assert/strict";
import test from "node:test";

import {
  IMPROV_ERROR,
  IMPROV_PACKET_TYPE,
  IMPROV_RPC,
  IMPROV_STATE,
  ImprovSerialClient,
  createImprovSerialStream,
  decodeImprovRpcResult,
  encodeImprovPacket,
  encodeImprovRpc,
  encodeImprovRpcResult,
  encodeWifiSettings,
  improvChecksum,
  improvErrorMessage,
  improvStateLabel,
  normalizeWifiNetworks,
  parseImprovPacket,
  sanitizeImprovUrl
} from "../docs/improv-serial.mjs";

const enc = new TextEncoder();
const dec = new TextDecoder();

function concatBytes(...chunks) {
  const total = chunks.reduce((sum, item) => sum + item.length, 0);
  const out = new Uint8Array(total);
  let offset = 0;
  for (const chunk of chunks) {
    out.set(chunk, offset);
    offset += chunk.length;
  }
  return out;
}

test("encodeImprovPacket produces spec-compliant IMPROV v1 framing with uint8 checksum and LF", () => {
  const packet = encodeImprovRpc(IMPROV_RPC.GET_CURRENT_STATE);
  // 6 header + 1 version + 1 type + 1 len + 2 payload (cmd=0x02, dataLen=0x00) + 1 checksum + 1 LF
  assert.equal(packet.length, 13);
  assert.equal(dec.decode(packet.subarray(0, 6)), "IMPROV");
  assert.equal(packet[6], 0x01);
  assert.equal(packet[7], IMPROV_PACKET_TYPE.RPC_COMMAND);
  assert.equal(packet[8], 0x02);
  assert.equal(packet[9], IMPROV_RPC.GET_CURRENT_STATE);
  assert.equal(packet[10], 0x00);
  assert.equal(packet[11], improvChecksum(packet, 11));
  assert.equal(packet[12], 0x0a);
});

test("encodeWifiSettings encodes UTF-8 SSID and password and enforces 32-byte SSID and WPA2/64-hex PSK bounds", () => {
  const frame = encodeWifiSettings("Garage-2.4", "s3cr3t!!");
  const payload = frame.subarray(9, 9 + frame[8]);
  const decoded = decodeImprovRpcResult(payload);
  assert.deepEqual(decoded, { command: IMPROV_RPC.SEND_WIFI_SETTINGS, strings: ["Garage-2.4", "s3cr3t!!"] });

  // Open network (empty password) is valid.
  const openFrame = encodeWifiSettings("GuestWiFi", "");
  assert.deepEqual(
    decodeImprovRpcResult(openFrame.subarray(9, 9 + openFrame[8])),
    { command: IMPROV_RPC.SEND_WIFI_SETTINGS, strings: ["GuestWiFi", ""] }
  );

  // 64-hex raw WPA PSK is valid (matching main/logic/wifi_credentials.hpp and setup.html).
  const rawPsk = "0123456789abcdef".repeat(4);
  const pskFrame = encodeWifiSettings("Garage-2.4", rawPsk);
  assert.deepEqual(
    decodeImprovRpcResult(pskFrame.subarray(9, 9 + pskFrame[8])),
    { command: IMPROV_RPC.SEND_WIFI_SETTINGS, strings: ["Garage-2.4", rawPsk] }
  );

  assert.throws(() => encodeWifiSettings("", "pass1234"), /1 to 32/);
  assert.throws(() => encodeWifiSettings("a".repeat(33), "pass1234"), /1 to 32/);
  assert.throws(() => encodeWifiSettings("MyNet", "short"), /8 to 63/);
  assert.throws(() => encodeWifiSettings("MyNet", "g".repeat(64)), /64-digit hexadecimal/);
  assert.throws(() => encodeWifiSettings("MyNet", "a".repeat(65)), /64-digit hexadecimal/);
  assert.throws(() => encodeWifiSettings("My\x00Net", "pass1234"), /NUL/);
  assert.throws(() => encodeWifiSettings("MyNet", "pass\x001234"), /NUL/);
});

test("createImprovSerialStream separates binary Improv packets from interleaved boot logs without corruption", () => {
  const packets = [];
  const invalid = [];
  const logChunks = [];
  const stream = createImprovSerialStream({
    onPacket: (packet) => packets.push(packet),
    onInvalidPacket: (info) => invalid.push(info),
    onLogBytes: (bytes) => logChunks.push(dec.decode(bytes))
  });

  const stateReady = encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.READY]);
  const deviceInfo = encodeImprovRpcResult(IMPROV_RPC.GET_DEVICE_INFO, ["tesla-key-esp32", "1.4.0", "ESP32-S3", "tesla-key"]);
  const combined = concatBytes(
    enc.encode("I (120) boot: starting\r\nIMPROVEMENT: normal log text\r\n"),
    enc.encode("I"), // overlapping prefix right before a real frame
    stateReady,
    enc.encode("IMPROV"), // bare header directly followed by a real frame ('I' at version byte)
    enc.encode("IMPROV\x01"), // version-matched prefix followed by 'I' at type byte
    deviceInfo,
    enc.encode("I (300) main: done\r\n")
  );

  // Feed 3 bytes at a time to exercise arbitrary USB-CDC chunk boundaries.
  for (let i = 0; i < combined.length; i += 3) {
    stream.push(combined.subarray(i, Math.min(combined.length, i + 3)));
  }
  stream.flush();

  assert.equal(invalid.length, 0);
  assert.equal(packets.length, 2);
  assert.deepEqual(packets[0], { type: IMPROV_PACKET_TYPE.CURRENT_STATE, state: IMPROV_STATE.READY });
  assert.deepEqual(packets[1], {
    type: IMPROV_PACKET_TYPE.RPC_RESULT,
    command: IMPROV_RPC.GET_DEVICE_INFO,
    strings: ["tesla-key-esp32", "1.4.0", "ESP32-S3", "tesla-key"]
  });
  assert.equal(
    logChunks.join(""),
    "I (120) boot: starting\r\nIMPROVEMENT: normal log text\r\nIIMPROVIMPROV\x01I (300) main: done\r\n"
  );
});

test("createImprovSerialStream rejects bad checksums without wedging subsequent frames", () => {
  const packets = [];
  const invalid = [];
  const stream = createImprovSerialStream({
    onPacket: (packet) => packets.push(packet),
    onInvalidPacket: (info) => invalid.push(info)
  });

  const corrupt = encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.READY]);
  corrupt[corrupt.length - 2] ^= 0xff; // flip checksum byte
  const valid = encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.PROVISIONED]);

  stream.push(concatBytes(corrupt, valid));
  stream.flush();

  assert.equal(invalid.length, 1);
  assert.equal(invalid[0].reason, "checksum");
  assert.deepEqual(packets, [{ type: IMPROV_PACKET_TYPE.CURRENT_STATE, state: IMPROV_STATE.PROVISIONED }]);
});

test("sanitizeImprovUrl accepts http/https URLs and rejects credentials, javascript, data, and invalid URLs", () => {
  assert.equal(sanitizeImprovUrl("http://tesla-key-esp32.local"), "http://tesla-key-esp32.local/");
  assert.equal(sanitizeImprovUrl("https://192.0.2.42/setup"), "https://192.0.2.42/setup");
  assert.equal(sanitizeImprovUrl("http://user:pass@tesla-key-esp32.local"), "");
  assert.equal(sanitizeImprovUrl("javascript:alert(1)"), "");
  assert.equal(sanitizeImprovUrl("data:text/html,hi"), "");
  assert.equal(sanitizeImprovUrl("not a url"), "");
});

test("normalizeWifiNetworks deduplicates by SSID keeping strongest RSSI and sorts descending", () => {
  const list = normalizeWifiNetworks([
    { ssid: "Garage", rssi: -78, secured: true },
    { ssid: "Home-2.4", rssi: -52, secured: true },
    { ssid: "Garage", rssi: -64, secured: true },
    { ssid: "", rssi: -40, secured: false },
    { ssid: "Guest", rssi: -70, secured: false }
  ]);
  assert.deepEqual(list, [
    { ssid: "Home-2.4", rssi: -52, secured: true },
    { ssid: "Garage", rssi: -64, secured: true },
    { ssid: "Guest", rssi: -70, secured: false }
  ]);
});

test("ImprovSerialClient probes, scans Wi-Fi, handles wrong password, and provisions cleanly", async () => {
  const sent = [];
  let client;
  const respond = (rawFrame) => {
    const parsed = parseImprovPacket(rawFrame[7], rawFrame.subarray(9, 9 + rawFrame[8]));
    queueMicrotask(() => client.feedPacket(parsed));
  };

  client = new ImprovSerialClient({
    write: async (bytes) => {
      sent.push(bytes);
      const rpc = decodeImprovRpcResult(bytes.subarray(9, 9 + bytes[8]));
      if (rpc.command === IMPROV_RPC.GET_CURRENT_STATE) {
        respond(encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.READY]));
      } else if (rpc.command === IMPROV_RPC.GET_DEVICE_INFO) {
        respond(encodeImprovRpcResult(IMPROV_RPC.GET_DEVICE_INFO, ["tesla-key-esp32", "1.4.0", "ESP32-C6", "tesla-key"]));
      } else if (rpc.command === IMPROV_RPC.GET_WIFI_NETWORKS) {
        respond(encodeImprovRpcResult(IMPROV_RPC.GET_WIFI_NETWORKS, ["Garage-IoT", "-66", "YES"]));
        respond(encodeImprovRpcResult(IMPROV_RPC.GET_WIFI_NETWORKS, ["Home-WiFi", "-48", "YES"]));
        respond(encodeImprovRpcResult(IMPROV_RPC.GET_WIFI_NETWORKS, ["Guest-Open", "-72", "NO"]));
        respond(encodeImprovRpcResult(IMPROV_RPC.GET_WIFI_NETWORKS, []));
      } else if (rpc.command === IMPROV_RPC.SEND_WIFI_SETTINGS) {
        const [ssid, pass] = rpc.strings;
        respond(encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.PROVISIONING]));
        if (pass !== "correct-pass") {
          respond(encodeImprovPacket(IMPROV_PACKET_TYPE.ERROR_STATE, [IMPROV_ERROR.UNABLE_TO_CONNECT]));
          respond(encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.READY]));
        } else {
          respond(encodeImprovPacket(IMPROV_PACKET_TYPE.CURRENT_STATE, [IMPROV_STATE.PROVISIONED]));
          respond(encodeImprovRpcResult(IMPROV_RPC.SEND_WIFI_SETTINGS, [`http://tesla-key-esp32.local/?ssid=${encodeURIComponent(ssid)}`]));
        }
      }
    }
  });

  const probed = await client.probe({ timeoutMs: 500 });
  assert.equal(probed.state, IMPROV_STATE.READY);
  assert.equal(probed.deviceInfo.firmware, "tesla-key-esp32");
  assert.equal(improvStateLabel(probed.state), "Ready");

  const networks = await client.scanNetworks({ timeoutMs: 500 });
  assert.deepEqual(networks, [
    { ssid: "Home-WiFi", rssi: -48, secured: true },
    { ssid: "Garage-IoT", rssi: -66, secured: true },
    { ssid: "Guest-Open", rssi: -72, secured: false }
  ]);

  await assert.rejects(
    () => client.provision({ ssid: "Home-WiFi", password: "wrong-pass", timeoutMs: 500 }),
    (error) => error.name === "ImprovProvisionError" && error.code === IMPROV_ERROR.UNABLE_TO_CONNECT
  );
  assert.match(improvErrorMessage(IMPROV_ERROR.UNABLE_TO_CONNECT), /Unable to connect/);

  const connected = await client.provision({ ssid: "Home-WiFi", password: "correct-pass", timeoutMs: 500 });
  assert.equal(connected.state, IMPROV_STATE.PROVISIONED);
  assert.equal(connected.redirectUrl, "http://tesla-key-esp32.local/?ssid=Home-WiFi");
  client.dispose();
});

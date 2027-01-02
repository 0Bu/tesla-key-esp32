// Improv Wi-Fi Serial v1 protocol codec, byte-stream demultiplexer, and async client.
// Specification: https://www.improv-wifi.com/serial/
//
// The ESP32 shares one serial stream (UART0 or native USB-Serial/JTAG) for both human-readable
// boot logs and binary Improv frames. createImprovSerialStream() extracts valid `IMPROV` frames
// from raw Web Serial chunks and forwards every non-frame byte untouched to the log decoder.

const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8", { fatal: false });

export const IMPROV_HEADER = Object.freeze([0x49, 0x4d, 0x50, 0x52, 0x4f, 0x56]); // "IMPROV"
export const IMPROV_VERSION = 0x01;

export const IMPROV_PACKET_TYPE = Object.freeze({
  CURRENT_STATE: 0x01,
  ERROR_STATE: 0x02,
  RPC_COMMAND: 0x03,
  RPC_RESULT: 0x04
});

export const IMPROV_STATE = Object.freeze({
  STOPPED: 0x00,
  AWAITING_AUTHORIZATION: 0x01,
  READY: 0x02,
  PROVISIONING: 0x03,
  PROVISIONED: 0x04
});

export const IMPROV_ERROR = Object.freeze({
  NONE: 0x00,
  INVALID_RPC: 0x01,
  UNKNOWN_RPC: 0x02,
  UNABLE_TO_CONNECT: 0x03,
  NOT_AUTHORIZED: 0x04,
  BAD_HOSTNAME: 0x05,
  UNKNOWN: 0xff
});

export const IMPROV_RPC = Object.freeze({
  SEND_WIFI_SETTINGS: 0x01,
  GET_CURRENT_STATE: 0x02,
  GET_DEVICE_INFO: 0x03,
  GET_WIFI_NETWORKS: 0x04
});

export const MAX_WIFI_SSID_BYTES = 32;
export const MAX_WIFI_PASSWORD_BYTES = 63;
export const WIFI_RAW_PSK_HEX_BYTES = 64;
const RAW_PSK_HEX_PATTERN = /^[0-9a-fA-F]{64}$/;

const VALID_PACKET_TYPES = new Set(Object.values(IMPROV_PACKET_TYPE));

export function improvStateLabel(state) {
  switch (state) {
    case IMPROV_STATE.STOPPED: return "Stopped";
    case IMPROV_STATE.AWAITING_AUTHORIZATION: return "Authorization required";
    case IMPROV_STATE.READY: return "Ready";
    case IMPROV_STATE.PROVISIONING: return "Connecting";
    case IMPROV_STATE.PROVISIONED: return "Connected";
    default: return `Unknown (0x${Number(state).toString(16)})`;
  }
}

export function improvErrorMessage(code) {
  switch (code) {
    case IMPROV_ERROR.NONE: return "";
    case IMPROV_ERROR.INVALID_RPC: return "Device rejected the Wi-Fi packet.";
    case IMPROV_ERROR.UNKNOWN_RPC: return "Device does not support this Improv command.";
    case IMPROV_ERROR.UNABLE_TO_CONNECT: return "Unable to connect to Wi-Fi. Check the network name and password.";
    case IMPROV_ERROR.NOT_AUTHORIZED: return "Press the device button to authorize Wi-Fi setup.";
    case IMPROV_ERROR.BAD_HOSTNAME: return "Device reported an invalid hostname.";
    default: return "Wi-Fi setup failed on the device.";
  }
}

export function sanitizeImprovUrl(raw) {
  if (typeof raw !== "string") return "";
  const trimmed = raw.trim();
  if (!trimmed) return "";
  try {
    const parsed = new URL(trimmed);
    if (parsed.protocol !== "http:" && parsed.protocol !== "https:") return "";
    if (parsed.username || parsed.password) return "";
    return parsed.toString();
  } catch (_error) {
    return "";
  }
}

export function improvChecksum(bytes, end = bytes.length) {
  let sum = 0;
  for (let i = 0; i < end; i++) sum = (sum + bytes[i]) & 0xff;
  return sum;
}

export function encodeImprovPacket(type, data = new Uint8Array(0), { trailingNewline = true } = {}) {
  if (!VALID_PACKET_TYPES.has(type)) throw new RangeError(`Unsupported Improv packet type: ${type}`);
  const payload = data instanceof Uint8Array ? data : Uint8Array.from(data);
  if (payload.length > 255) throw new RangeError("Improv packet payload exceeds 255 bytes.");
  const packetLength = IMPROV_HEADER.length + 3 + payload.length + 1 + (trailingNewline ? 1 : 0);
  const out = new Uint8Array(packetLength);
  out.set(IMPROV_HEADER, 0);
  out[6] = IMPROV_VERSION;
  out[7] = type;
  out[8] = payload.length;
  out.set(payload, 9);
  const checksumIndex = 9 + payload.length;
  out[checksumIndex] = improvChecksum(out, checksumIndex);
  if (trailingNewline) out[checksumIndex + 1] = 0x0a;
  return out;
}

export function encodeImprovRpc(command, strings = []) {
  const encodedStrings = strings.map((item) => {
    const bytes = encoder.encode(String(item ?? ""));
    if (bytes.length > 255) throw new RangeError("Improv RPC string exceeds 255 bytes.");
    return bytes;
  });
  let stringsLength = 0;
  for (const bytes of encodedStrings) stringsLength += 1 + bytes.length;
  if (stringsLength + 2 > 255) throw new RangeError("Improv RPC command exceeds 255 bytes.");
  const payload = new Uint8Array(2 + stringsLength);
  payload[0] = command & 0xff;
  payload[1] = stringsLength;
  let offset = 2;
  for (const bytes of encodedStrings) {
    payload[offset++] = bytes.length;
    payload.set(bytes, offset);
    offset += bytes.length;
  }
  return encodeImprovPacket(IMPROV_PACKET_TYPE.RPC_COMMAND, payload);
}

export function encodeImprovRpcResult(command, strings = [], options = {}) {
  const encodedStrings = strings.map((item) => {
    const bytes = encoder.encode(String(item ?? ""));
    if (bytes.length > 255) throw new RangeError("Improv RPC result string exceeds 255 bytes.");
    return bytes;
  });
  let stringsLength = 0;
  for (const bytes of encodedStrings) stringsLength += 1 + bytes.length;
  if (stringsLength + 2 > 255) throw new RangeError("Improv RPC result exceeds 255 bytes.");
  const payload = new Uint8Array(2 + stringsLength);
  payload[0] = command & 0xff;
  payload[1] = stringsLength;
  let offset = 2;
  for (const bytes of encodedStrings) {
    payload[offset++] = bytes.length;
    payload.set(bytes, offset);
    offset += bytes.length;
  }
  return encodeImprovPacket(IMPROV_PACKET_TYPE.RPC_RESULT, payload, options);
}

export function encodeWifiSettings(ssid, password = "") {
  const ssidText = String(ssid ?? "");
  const passwordText = String(password ?? "");
  const ssidBytes = encoder.encode(ssidText);
  const passwordBytes = encoder.encode(passwordText);
  if (ssidBytes.length < 1 || ssidBytes.length > MAX_WIFI_SSID_BYTES) {
    throw new RangeError(`Wi-Fi network name must be 1 to ${MAX_WIFI_SSID_BYTES} UTF-8 bytes.`);
  }
  if (ssidText.includes("\0") || passwordText.includes("\0")) {
    throw new RangeError("Wi-Fi credentials must not contain NUL characters.");
  }
  const passValid = passwordBytes.length === 0 ||
    (passwordBytes.length >= 8 && passwordBytes.length <= MAX_WIFI_PASSWORD_BYTES) ||
    (passwordBytes.length === WIFI_RAW_PSK_HEX_BYTES && RAW_PSK_HEX_PATTERN.test(passwordText));
  if (!passValid) {
    throw new RangeError("Wi-Fi password must be empty, 8 to 63 UTF-8 bytes, or a 64-digit hexadecimal PSK.");
  }
  return encodeImprovRpc(IMPROV_RPC.SEND_WIFI_SETTINGS, [ssidText, passwordText]);
}

export function decodeImprovRpcResult(data) {
  if (!(data instanceof Uint8Array) || data.length < 2) return null;
  const command = data[0];
  const stringsLength = data[1];
  if (data.length !== 2 + stringsLength) return null;
  const strings = [];
  let offset = 2;
  while (offset < data.length) {
    const length = data[offset++];
    if (offset + length > data.length) return null;
    strings.push(decoder.decode(data.subarray(offset, offset + length)));
    offset += length;
  }
  return { command, strings };
}

export function parseImprovPacket(type, data) {
  switch (type) {
    case IMPROV_PACKET_TYPE.CURRENT_STATE:
      if (data.length !== 1) return null;
      return { type, state: data[0] };
    case IMPROV_PACKET_TYPE.ERROR_STATE:
      if (data.length !== 1) return null;
      return { type, error: data[0] };
    case IMPROV_PACKET_TYPE.RPC_RESULT: {
      const rpc = decodeImprovRpcResult(data);
      if (!rpc) return null;
      return { type, command: rpc.command, strings: rpc.strings };
    }
    case IMPROV_PACKET_TYPE.RPC_COMMAND: {
      const rpc = decodeImprovRpcResult(data);
      if (!rpc) return null;
      return { type, command: rpc.command, strings: rpc.strings };
    }
    default:
      return null;
  }
}

export function normalizeWifiNetworks(entries) {
  const bySsid = new Map();
  for (const entry of entries || []) {
    if (!entry || typeof entry.ssid !== "string" || !entry.ssid) continue;
    const rssi = Number.isFinite(entry.rssi) ? entry.rssi : -127;
    const secured = Boolean(entry.secured);
    const existing = bySsid.get(entry.ssid);
    if (!existing || rssi > existing.rssi) {
      bySsid.set(entry.ssid, { ssid: entry.ssid, rssi, secured });
    }
  }
  return Array.from(bySsid.values()).sort((a, b) => (b.rssi - a.rssi) || a.ssid.localeCompare(b.ssid));
}

export function parseWifiNetworkEntry(strings) {
  if (!Array.isArray(strings) || strings.length < 2) return null;
  const ssid = String(strings[0] || "");
  if (!ssid) return null;
  const rssi = Number.parseInt(String(strings[1] || ""), 10);
  const auth = String(strings[2] || "").trim().toUpperCase();
  const secured = auth === "YES" || auth === "TRUE" || auth === "1" || (auth !== "" && auth !== "NO" && auth !== "FALSE" && auth !== "0" && auth !== "OPEN");
  return { ssid, rssi: Number.isFinite(rssi) ? rssi : -127, secured };
}

export function parseDeviceInfo(strings) {
  if (!Array.isArray(strings) || strings.length < 1) return null;
  return {
    firmware: String(strings[0] || ""),
    version: String(strings[1] || ""),
    chipFamily: String(strings[2] || ""),
    name: String(strings[3] || "")
  };
}

// Separates binary Improv Serial frames from ordinary console output on one shared byte stream.
export function createImprovSerialStream({ onPacket = () => {}, onLogBytes = () => {}, onInvalidPacket = () => {} } = {}) {
  let frameBuffer = [];
  let expectedLength = -1;
  let swallowTrailingCr = false;
  let swallowTrailingLf = false;

  const emitLog = (bytes) => {
    if (bytes.length > 0) onLogBytes(bytes instanceof Uint8Array ? bytes : Uint8Array.from(bytes));
  };

  const resetFrame = () => {
    frameBuffer = [];
    expectedLength = -1;
  };

  const pushByte = (byte, logOut) => {
    if (swallowTrailingCr) {
      swallowTrailingCr = false;
      if (byte === 0x0d) { swallowTrailingLf = true; return; }
      if (byte === 0x0a) return;
    } else if (swallowTrailingLf) {
      swallowTrailingLf = false;
      if (byte === 0x0a) return;
    }

    if (frameBuffer.length < IMPROV_HEADER.length) {
      if (byte === IMPROV_HEADER[frameBuffer.length]) {
        frameBuffer.push(byte);
        return;
      }
      if (frameBuffer.length > 0) {
        // Re-check whether the mismatched byte starts a fresh "IMPROV" header (e.g. "IIMPROV").
        for (const held of frameBuffer) logOut.push(held);
        frameBuffer = [];
        if (byte === IMPROV_HEADER[0]) {
          frameBuffer.push(byte);
          return;
        }
      }
      logOut.push(byte);
      return;
    }

    frameBuffer.push(byte);
    const len = frameBuffer.length;
    if (len === 7) {
      if (byte !== IMPROV_VERSION) {
        if (byte === IMPROV_HEADER[0]) {
          for (let i = 0; i < frameBuffer.length - 1; i++) logOut.push(frameBuffer[i]);
          frameBuffer = [byte];
          expectedLength = -1;
        } else {
          for (const held of frameBuffer) logOut.push(held);
          resetFrame();
        }
      }
      return;
    }
    if (len === 8) {
      if (!VALID_PACKET_TYPES.has(byte)) {
        if (byte === IMPROV_HEADER[0]) {
          for (let i = 0; i < frameBuffer.length - 1; i++) logOut.push(frameBuffer[i]);
          frameBuffer = [byte];
          expectedLength = -1;
        } else {
          for (const held of frameBuffer) logOut.push(held);
          resetFrame();
        }
      }
      return;
    }
    if (len === 9) {
      expectedLength = 10 + byte; // 6 header + 1 ver + 1 type + 1 len + payload + 1 checksum
      return;
    }
    if (expectedLength > 0 && len === expectedLength) {
      const raw = Uint8Array.from(frameBuffer);
      const expectedChecksum = improvChecksum(raw, raw.length - 1);
      const actualChecksum = raw[raw.length - 1];
      const type = raw[7];
      const payload = raw.subarray(9, raw.length - 1);
      resetFrame();
      if (expectedChecksum !== actualChecksum) {
        onInvalidPacket({ reason: "checksum", type, raw });
        return;
      }
      const parsed = parseImprovPacket(type, payload);
      if (!parsed) {
        onInvalidPacket({ reason: "payload", type, raw });
        return;
      }
      // Consume one optional CR/LF line terminator written after a serial Improv frame.
      swallowTrailingCr = true;
      if (logOut.length > 0) {
        emitLog(Uint8Array.from(logOut));
        logOut.length = 0;
      }
      onPacket(parsed);
    }
  };

  return {
    push(chunk) {
      if (!chunk || !chunk.length) return;
      const bytes = chunk instanceof Uint8Array ? chunk : new Uint8Array(chunk);
      const logOut = [];
      for (let i = 0; i < bytes.length; i++) pushByte(bytes[i], logOut);
      if (logOut.length > 0) emitLog(Uint8Array.from(logOut));
    },
    flush() {
      swallowTrailingCr = false;
      swallowTrailingLf = false;
      if (frameBuffer.length > 0) {
        const leftover = Uint8Array.from(frameBuffer);
        resetFrame();
        emitLog(leftover);
      }
    }
  };
}

export class ImprovSerialClient {
  constructor({
    write,
    onState = () => {},
    onError = () => {},
    onDeviceInfo = () => {},
    onRedirectUrl = () => {},
    onTrace = null
  }) {
    if (typeof write !== "function") throw new TypeError("ImprovSerialClient requires a write function.");
    this._write = write;
    this._onState = onState;
    this._onError = onError;
    this._onDeviceInfo = onDeviceInfo;
    this._onRedirectUrl = onRedirectUrl;
    this._onTrace = typeof onTrace === "function" ? onTrace : null;
    this.state = null;
    this.error = IMPROV_ERROR.NONE;
    this.deviceInfo = null;
    this.redirectUrl = "";
    this.detected = false;
    this._disposed = false;
    this._waiters = new Set();
    this._scanCollector = null;
  }

  _trace(message) {
    if (this._onTrace) this._onTrace(`IMPROV ${message}`);
  }

  _createWaiter(predicate, timeoutMs, timeoutMessage) {
    if (this._disposed) {
      const error = new Error("Improv session closed.");
      return { promise: Promise.reject(error), cancel: () => {} };
    }
    let waiter;
    const promise = new Promise((resolve, reject) => {
      waiter = {
        predicate,
        resolve: (value) => {
          clearTimeout(waiter.timer);
          this._waiters.delete(waiter);
          resolve(value);
        },
        reject: (error) => {
          clearTimeout(waiter.timer);
          this._waiters.delete(waiter);
          reject(error);
        },
        timer: setTimeout(() => {
          this._waiters.delete(waiter);
          const error = new Error(timeoutMessage);
          error.name = "ImprovTimeoutError";
          reject(error);
        }, timeoutMs)
      };
      this._waiters.add(waiter);
    });
    promise.catch(() => {});
    return {
      promise,
      cancel: (error) => {
        if (this._waiters.has(waiter)) waiter.reject(error);
      }
    };
  }

  feedPacket(packet) {
    if (this._disposed || !packet) return;
    this.detected = true;
    if (packet.type === IMPROV_PACKET_TYPE.CURRENT_STATE) {
      this.state = packet.state;
      this._trace(`rx state=${improvStateLabel(packet.state)} (0x${packet.state.toString(16)})`);
      this._onState(packet.state);
    } else if (packet.type === IMPROV_PACKET_TYPE.ERROR_STATE) {
      this.error = packet.error;
      this._trace(`rx error=0x${packet.error.toString(16)}`);
      this._onError(packet.error);
    } else if (packet.type === IMPROV_PACKET_TYPE.RPC_RESULT) {
      this._trace(`rx rpcResult cmd=0x${packet.command.toString(16)} strings=${packet.strings.length}`);
      if (packet.command === IMPROV_RPC.GET_DEVICE_INFO) {
        const info = parseDeviceInfo(packet.strings);
        if (info) {
          this.deviceInfo = info;
          this._onDeviceInfo(info);
        }
      } else if (packet.command === IMPROV_RPC.SEND_WIFI_SETTINGS || packet.command === IMPROV_RPC.GET_CURRENT_STATE) {
        const url = sanitizeImprovUrl(packet.strings[0] || "");
        if (url) {
          this.redirectUrl = url;
          this._onRedirectUrl(url);
        }
      } else if (packet.command === IMPROV_RPC.GET_WIFI_NETWORKS && this._scanCollector) {
        if (packet.strings.length === 0) {
          const collector = this._scanCollector;
          this._scanCollector = null;
          collector.finish();
        } else {
          const parsed = parseWifiNetworkEntry(packet.strings);
          if (parsed) this._scanCollector.entries.push(parsed);
        }
      }
    }

    for (const waiter of Array.from(this._waiters)) {
      let outcome;
      try { outcome = waiter.predicate(packet); } catch (error) { waiter.reject(error); continue; }
      if (outcome && outcome.done) {
        if (outcome.error) waiter.reject(outcome.error);
        else waiter.resolve(outcome.value);
      }
    }
  }

  async _send(packet, label) {
    if (this._disposed) throw new Error("Improv session closed.");
    this._trace(`tx ${label} (${packet.length} B)`);
    await this._write(packet);
  }

  async probe({ timeoutMs = 1500, fetchDeviceInfo = true } = {}) {
    const stateWait = this._createWaiter(
      (packet) => (packet.type === IMPROV_PACKET_TYPE.CURRENT_STATE ? { done: true, value: packet.state } : null),
      timeoutMs,
      "Improv Serial probe timed out."
    );
    try {
      await this._send(encodeImprovRpc(IMPROV_RPC.GET_CURRENT_STATE), "GET_CURRENT_STATE");
    } catch (error) {
      stateWait.cancel(error);
      throw error;
    }
    let state;
    try {
      state = await stateWait.promise;
    } catch (error) {
      if (error?.name === "ImprovTimeoutError") return null;
      throw error;
    }
    if (fetchDeviceInfo && !this._disposed) {
      try {
        await this.requestDeviceInfo({ timeoutMs: Math.min(timeoutMs, 1200) });
      } catch (_error) {
        // Device info is optional in Improv Serial; keep the detected state.
      }
    }
    return { state, deviceInfo: this.deviceInfo, redirectUrl: this.redirectUrl };
  }

  async requestDeviceInfo({ timeoutMs = 1500 } = {}) {
    const wait = this._createWaiter(
      (packet) => (packet.type === IMPROV_PACKET_TYPE.RPC_RESULT && packet.command === IMPROV_RPC.GET_DEVICE_INFO
        ? { done: true, value: parseDeviceInfo(packet.strings) } : null),
      timeoutMs,
      "Device info request timed out."
    );
    try {
      await this._send(encodeImprovRpc(IMPROV_RPC.GET_DEVICE_INFO), "GET_DEVICE_INFO");
    } catch (error) {
      wait.cancel(error);
      throw error;
    }
    return wait.promise;
  }

  async scanNetworks({ timeoutMs = 10000 } = {}) {
    if (this._disposed) throw new Error("Improv session closed.");
    if (this._scanCollector) {
      this._scanCollector.cancel(new Error("Superseded by a newer Wi-Fi scan."));
      this._scanCollector = null;
    }
    return new Promise((resolve, reject) => {
      const collector = {
        entries: [],
        timer: null,
        finish: () => {
          clearTimeout(collector.timer);
          resolve(normalizeWifiNetworks(collector.entries));
        },
        cancel: (error) => {
          clearTimeout(collector.timer);
          reject(error);
        }
      };
      collector.timer = setTimeout(() => {
        if (this._scanCollector === collector) this._scanCollector = null;
        if (collector.entries.length > 0) resolve(normalizeWifiNetworks(collector.entries));
        else {
          const error = new Error("Wi-Fi scan timed out.");
          error.name = "ImprovTimeoutError";
          reject(error);
        }
      }, timeoutMs);
      this._scanCollector = collector;
      this._send(encodeImprovRpc(IMPROV_RPC.GET_WIFI_NETWORKS), "GET_WIFI_NETWORKS").catch((error) => {
        if (this._scanCollector === collector) this._scanCollector = null;
        collector.cancel(error);
      });
    });
  }

  async provision({ ssid, password = "", timeoutMs = 30000 } = {}) {
    const frame = encodeWifiSettings(ssid, password);
    this.error = IMPROV_ERROR.NONE;
    if (this._disposed) throw new Error("Improv session closed.");
    let ownWaiter = null;
    const wait = new Promise((resolve, reject) => {
      let urlGraceTimer = null;
      const cleanup = () => {
        clearTimeout(waiter.timer);
        if (urlGraceTimer) clearTimeout(urlGraceTimer);
        this._waiters.delete(waiter);
      };
      const waiter = {
        predicate: (packet) => {
          if (packet.type === IMPROV_PACKET_TYPE.ERROR_STATE && packet.error !== IMPROV_ERROR.NONE) {
            const error = new Error(improvErrorMessage(packet.error));
            error.name = "ImprovProvisionError";
            error.code = packet.error;
            return { done: true, error };
          }
          if (packet.type === IMPROV_PACKET_TYPE.RPC_RESULT && packet.command === IMPROV_RPC.SEND_WIFI_SETTINGS) {
            const url = sanitizeImprovUrl(packet.strings[0] || "") || this.redirectUrl;
            return { done: true, value: { state: IMPROV_STATE.PROVISIONED, redirectUrl: url } };
          }
          if (packet.type === IMPROV_PACKET_TYPE.CURRENT_STATE && packet.state === IMPROV_STATE.PROVISIONED) {
            if (this.redirectUrl) {
              return { done: true, value: { state: IMPROV_STATE.PROVISIONED, redirectUrl: this.redirectUrl } };
            }
            if (!urlGraceTimer) {
              urlGraceTimer = setTimeout(() => {
                waiter.resolve({ state: IMPROV_STATE.PROVISIONED, redirectUrl: this.redirectUrl });
              }, 350);
            }
          }
          return null;
        },
        resolve: (value) => { cleanup(); resolve(value); },
        reject: (error) => { cleanup(); reject(error); },
        timer: setTimeout(() => {
          cleanup();
          const error = new Error("Timed out waiting for the device to join Wi-Fi.");
          error.name = "ImprovTimeoutError";
          reject(error);
        }, timeoutMs)
      };
      ownWaiter = waiter;
      this._waiters.add(waiter);
    });
    wait.catch(() => {});
    try {
      await this._send(frame, "SEND_WIFI_SETTINGS");
    } catch (error) {
      if (ownWaiter && this._waiters.has(ownWaiter)) ownWaiter.reject(error);
      throw error;
    }
    return wait;
  }

  dispose() {
    this._disposed = true;
    if (this._scanCollector) {
      this._scanCollector.cancel(new Error("Improv session closed."));
      this._scanCollector = null;
    }
    for (const waiter of Array.from(this._waiters)) {
      waiter.reject(new Error("Improv session closed."));
    }
    this._waiters.clear();
  }
}

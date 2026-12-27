// SPDX-License-Identifier: MIT
// IC-705 updater importer for the web engine: the visitor's own Icom update file (705E140.dat, 705J140.dat, ...)
// -> the 64 MiB flash image of a factory radio, in the page; nothing is uploaded. JavaScript port of
// host/tools/ic705_flash.py (same format notes there). Plain script: defines IC705_IMPORT; also works as a module.
//   IC705_IMPORT.importUpdater(ArrayBuffer | File | Blob [, {progress(step, fraction)}])
//     -> {model:'IC-705', version:'1.40'.., kind:'stock', image:Uint8Array(64 MiB)}; throws Error with a clear text
'use strict';
const IC705_IMPORT = (() => {
  const HEADER_LEN = 0x64, DOMAIN_LEN = 0x9C0000, DOMAIN_FIELD = 0x38, DIGEST_LEN = 16, KEY = 0x19;
  const SLOT_A_END = 0x600000, RESOURCES = 0xC00000, FLASH_LEN = 64 << 20;
  const VECTORS = [0x18, 0xf0, 0x9f, 0xe5, 0x18, 0xf0, 0x9f, 0xe5];

  // MD5 (RFC 1321), our own small implementation: WebCrypto has none
  const S = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21];
  const K = Array.from({ length: 64 }, (_, i) => Math.floor(Math.abs(Math.sin(i + 1)) * 2 ** 32) >>> 0);
  function md5(bytes) {
    const n = bytes.length, total = ((n + 8) >> 6) + 1 << 6;
    let a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    const tail = new Uint8Array(total - (n & ~63));
    tail.set(bytes.subarray(n & ~63)); tail[n & 63] = 0x80;
    const tv = new DataView(tail.buffer);
    tv.setUint32(tail.length - 8, (n * 8) >>> 0, true); tv.setUint32(tail.length - 4, Math.floor(n / 2 ** 29), true);
    const M = new Uint32Array(16);
    const main = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    for (let off = 0; off < total; off += 64) {
      const fromTail = off >= (n & ~63);
      for (let j = 0; j < 16; j++) M[j] = fromTail ? tv.getUint32(off - (n & ~63) + 4 * j, true) : main.getUint32(off + 4 * j, true);
      let A = a0, B = b0, C = c0, D = d0;
      for (let i = 0; i < 64; i++) {
        let F, g;
        if (i < 16) { F = (B & C) | (~B & D); g = i; }
        else if (i < 32) { F = (D & B) | (~D & C); g = (5 * i + 1) & 15; }
        else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) & 15; }
        else { F = C ^ (B | ~D); g = (7 * i) & 15; }
        F = (F + A + K[i] + M[g]) | 0;
        A = D; D = C; C = B;
        const s = S[(i >> 4) * 4 + (i & 3)];
        B = (B + ((F << s) | (F >>> (32 - s)))) | 0;
      }
      a0 = (a0 + A) | 0; b0 = (b0 + B) | 0; c0 = (c0 + C) | 0; d0 = (d0 + D) | 0;
    }
    const out = new Uint8Array(16), ov = new DataView(out.buffer);
    [a0, b0, c0, d0].forEach((v, i) => ov.setUint32(4 * i, v, true));
    return out;
  }

  const refuse = t => { throw new Error('Not an IC-705 update file I can use: ' + t); };
  async function importUpdater(input, opts = {}) {
    const progress = opts.progress || (() => {});
    const raw = new Uint8Array(input instanceof ArrayBuffer ? input : await input.arrayBuffer());
    const end = HEADER_LEN + DOMAIN_LEN;
    if (raw.length < end + DIGEST_LEN) refuse(`too short (${raw.length} bytes). Choose Icom's IC-705 firmware file, e.g. 705E140.dat.`);
    const hv = new DataView(raw.buffer, raw.byteOffset);
    if (hv.getUint32(DOMAIN_FIELD, true) !== DOMAIN_LEN) refuse('the header does not give the IC-705 firmware length.');
    progress('checking', 0);
    const domain = raw.subarray(HEADER_LEN, end), want = raw.subarray(end, end + DIGEST_LEN), got = md5(domain);
    if (!got.every((x, i) => x === want[i])) refuse('the checksum does not match: the file is damaged or not an official update file.');
    progress('decoding', 0.5);
    let p = 0;
    for (let i = 4; i < 12; i++) p = (p + raw[i]) & 0xFF;          // the version field's byte sum
    const body = new Uint8Array(DOMAIN_LEN), k = (HEADER_LEN - KEY) & 0xFF;
    for (let i = 0; i < DOMAIN_LEN; i++) { p = domain[i] ^ ((p + k + i) & 0xFF); body[i] = p; }
    if (!VECTORS.every((x, i) => body[i] === x)) refuse('the decoded start is not ARM code.');
    const image = new Uint8Array(FLASH_LEN).fill(0xFF);
    image.set(body.subarray(0, SLOT_A_END), 0);
    image.set(body.subarray(SLOT_A_END), RESOURCES);
    const verField = String.fromCharCode(...raw.subarray(4, 12)).replace(/\0.*$/, '').trim();
    // the firmware version is in Icom's file name (705E140.dat = 1.40, E version); the header field is the container's
    const m = typeof input.name === 'string' && /705([A-Z]+)(\d)(\d\d)/i.exec(input.name);
    progress('done', 1);
    return { model: 'IC-705', version: m ? `${m[2]}.${m[3]}` : '', region: m ? m[1].toUpperCase() : '', container: verField,
             kind: 'stock', image };
  }
  return { importUpdater, md5 };
})();
if (typeof module === 'object' && module.exports) module.exports = IC705_IMPORT;

// SPDX-License-Identifier: GPL-3.0-or-later
// Packs addons into .qnt files and makes stores out of them (docs/STORE.md). Node built-ins only.
//   node tools/qnt.mjs pack ADDON_FOLDER [OUT.qnt]
//   node tools/qnt.mjs store FOLDER_WITH_ADDON_FOLDERS OUT_FOLDER [ADDRESS]
// ADDRESS is where the .qnt files will be, if not beside catalog.json; {id} and {version} are filled in.
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, readdirSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { crc32, deflateRawSync } from 'node:zlib';

const own = ['addon.log', 'settings.json'];  // made while the addon runs, may hold a login
/** The same folder always gives the same file: no dates go in. */
export function pack(folder) {
  const about = JSON.parse(readFileSync(join(folder, 'addon.json'), 'utf8'));
  if (!/^[a-z0-9][a-z0-9.-]{0,63}$/.test(about.id ?? '')) throw new Error(`${folder}: addon.json needs an id of small letters, digits, . and -`);
  if (!about.name || !/^[A-Za-z0-9.+-]{1,30}$/.test(about.version ?? '')) throw new Error(`${folder}: addon.json needs a name and a version`);
  const names = readdirSync(folder).filter((f) => !f.startsWith('.') && !own.includes(f) && statSync(join(folder, f)).isFile()).sort();
  if (!names.includes('addon.elf')) throw new Error(`${folder}: there is no addon.elf`);
  const bad = names.find((f) => !/^[a-z0-9_][a-z0-9_.-]{0,63}$/.test(f));
  if (bad) throw new Error(`${folder}: ${bad} needs a name of small letters, digits, ., _ and -`);
  if (names.length > 20) throw new Error(`${folder}: more than 20 files`);
  const parts = [], list = [];
  let at = 0;
  for (const f of names) {
    const data = readFileSync(join(folder, f)), body = deflateRawSync(data, { level: 9 }), h = Buffer.alloc(26);
    h.writeUInt16LE(20, 0); h.writeUInt16LE(8, 4); h.writeUInt16LE(0x21, 8);  // needs 2.0, deflate, 1 January 1980
    h.writeUInt32LE(crc32(data), 10); h.writeUInt32LE(body.length, 14); h.writeUInt32LE(data.length, 18); h.writeUInt16LE(f.length, 22);
    const where = Buffer.alloc(14);
    where.writeUInt32LE(at, 10);
    parts.push(Buffer.from('PK\x03\x04'), h, Buffer.from(f), body);
    list.push(Buffer.from('PK\x01\x02\x14\x00', 'latin1'), h, where, Buffer.from(f));
    at += 30 + f.length + body.length;
  }
  const names2 = Buffer.concat(list), end = Buffer.alloc(18);
  end.writeUInt16LE(names.length, 4); end.writeUInt16LE(names.length, 6); end.writeUInt32LE(names2.length, 8); end.writeUInt32LE(at, 12);
  return { about, data: Buffer.concat([...parts, names2, Buffer.from('PK\x05\x06'), end]) };
}
const promise = (url, data) => ({ url, sha256: createHash('sha256').update(data).digest('hex'), size: data.length });

export function store(from, out, address = '{id}.qnt') {
  mkdirSync(join(out, 'icons'), { recursive: true });
  const addons = readdirSync(from).filter((f) => statSync(join(from, f)).isDirectory()).sort().map((f) => {
    const { about: { id, name, version, description = '', author = '' }, data } = pack(join(from, f));
    writeFileSync(join(out, `${id}.qnt`), data);
    const entry = { id, name, version, description, author, ...promise(address.replaceAll('{id}', id).replaceAll('{version}', version), data) };
    if (readdirSync(join(from, f)).includes('icon.png')) {
      const icon = readFileSync(join(from, f, 'icon.png'));
      writeFileSync(join(out, 'icons', `${id}.png`), icon);
      entry.icon = promise(`icons/${id}.png`, icon);
    }
    return entry;
  });
  writeFileSync(join(out, 'catalog.json'), JSON.stringify({ format: 1, addons }, null, 2) + '\n');
  return addons;
}

if (process.argv[1]?.endsWith('qnt.mjs')) {
  const [what, from, out, address] = process.argv.slice(2);
  if (what === 'pack' && from) {
    const { about, data } = pack(from), to = out ?? `${about.id}.qnt`;
    writeFileSync(to, data);
    console.log(to, data.length);
  } else if (what === 'store' && out) for (const a of store(from, out, address)) console.log(a.id, a.version, a.size);
  else { console.error('usage: qnt.mjs pack ADDON_FOLDER [OUT.qnt] | store FOLDER OUT [ADDRESS]'); process.exit(2); }
}

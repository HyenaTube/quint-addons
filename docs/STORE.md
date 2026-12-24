# Addons, `.qnt` files and stores

An addon comes as one file that ends in `.qnt`. Quint itself brings none. There are two ways to install one, both in the **Store** of Quint:

- **From a store on the internet.** Quint's own is [quint-addons](https://github.com/HyenaTube/quint-addons). Other
  people's can be added in the **Settings** of Quint.
- **From a USB drive.** Put the `.qnt` file on it, not into a folder, plug it in and press **Look now** in the Store.
  Without a drive, the folder `/data/quint/qnt` on the console works as well.

**An addon is a program that can do everything on the console.** The checks below make sure that you get what its maker
packed, not that it is harmless. Only install addons of people you trust.

## Make a `.qnt` file

1. Build your addon for the PS5. How it talks to Quint is in [api/openapi.json](../api/openapi.json).
2. Put these into a folder, without folders inside:

   | File | |
   |---|---|
   | `addon.elf` | The program |
   | `addon.json` | `id`, `name`, `version`, `description`, `author` |
   | `icon.png` | 512 x 512, optional |
   | up to 17 others | Whatever your addon reads |

3. `node tools/qnt.mjs pack MY_FOLDER`

A `.qnt` file is an ordinary zip file, so any zip program can make one too. The id has small letters, digits, `.` and
`-`, and stays the same forever. For an update raise `version`; numbers count as numbers, so 1.10 comes after 1.9.

## Settings of an addon

An addon describes its settings with `PUT /v1/settings`, and Quint shows them on the addon's page: `text`, `password`,
`toggle`, `choice`, `button` and `info`. If that is not enough, an addon can show a web page of its own there:

```json
{ "key": "page", "type": "page", "label": "My page", "value": "http://127.0.0.1:8766/" }
```

- The addon serves the page itself, and only `http://127.0.0.1:PORT/` is allowed. Answer nobody but the console there.
- To get the height it needs, the page calls `parent.postMessage({ height: 900 }, '*')`.
- Quint up to 0.5.1 does not know `page` and answers 422 to the whole form. Send ordinary fields then, as
  `addons/pip/pip.cpp` does.

## Make a store

1. Put the folders of your addons into one folder.
2. `node tools/qnt.mjs store THAT_FOLDER OUT`
3. Put `OUT` on any https server. The address of its `catalog.json` is your store.

```json
{
  "format": 1,
  "addons": [{
    "id": "my-addon", "name": "My addon", "version": "1.0", "description": "What it does", "author": "Me",
    "url": "my-addon.qnt", "sha256": "…", "size": 123456,
    "icon": { "url": "icons/my-addon.png", "sha256": "…", "size": 4567 }
  }]
}
```

An address may be relative to the catalogue. An addon may have up to 64 MB, the catalogue 1 MB.

## What is checked

- Stores: only https with the usual certificates, and the size and SHA-256 of every file.
- Every `.qnt` file: that it is whole, holds a program for the PS5 and names no files outside its own folder. An addon
  is installed completely or not at all.
- Where an addon came from is kept. Another store cannot update or replace it. A `.qnt` file from a USB drive can
  replace anything, after asking.
- The core itself never leaves the console. A program of its own (`addons/online`) does one job and ends.

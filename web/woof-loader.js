(function () {
  const moduleObject = globalThis.Module || (globalThis.Module = {});
  const previousOnRuntimeInitialized = moduleObject.onRuntimeInitialized;

  moduleObject.noInitialRun = true;
  moduleObject.onRuntimeInitialized = function () {
    if (previousOnRuntimeInitialized) {
      try {
        previousOnRuntimeInitialized.call(this);
      } catch (error) {
        console.warn(error);
      }
    }

    updateLoading("Starting engine...", 0.98, 1);
    callMain(moduleObject.arguments || []);
    requestAnimationFrame(() => {
      if (moduleObject.showPlayOverlay) {
        moduleObject.showPlayOverlay();
      }
    });
  };

  const iwadNames = [
    "doom2.wad",
    "plutonia.wad",
    "tnt.wad",
    "doom.wad",
    "doomu.wad",
    "doom1.wad",
    "freedoom2.wad",
    "freedoom1.wad",
    "freedm.wad",
    "chex.wad",
    "chex3v.wad",
    "chex3d2.wad",
    "hacx.wad",
    "rekkrsa.wad",
    "rekkrsl.wad",
  ];

  function setStatus(text) {
    if (moduleObject.setStatus) {
      moduleObject.setStatus(text);
    }
  }

  function updateLoading(label, loaded, total, unit) {
    if (moduleObject.updateLoading) {
      moduleObject.updateLoading(label, loaded, total, unit);
    } else {
      setStatus(label);
    }
  }

  function queryValue(name) {
    return new URLSearchParams(globalThis.location.search).get(name);
  }

  function wadUrlFromQuery() {
    return queryValue("wad") || queryValue("iwad");
  }

  function soundFontUrlFromQuery() {
    return queryValue("sf2") || queryValue("soundfont");
  }

  function splitArgs(value) {
    if (!value) {
      return [];
    }
    const match = value.match(/"([^"]*)"|'([^']*)'|[^\s]+/g) || [];
    return match.map((arg) => arg.replace(/^(['"])(.*)\1$/, "$2"));
  }

  function sanitizeFilename(name, fallback = "web-iwad.wad") {
    const base = (name || fallback).split(/[\\/]/).pop() || fallback;
    const clean = base.replace(/[^A-Za-z0-9._-]/g, "_");
    return /\.[A-Za-z0-9]+$/.test(clean) ? clean : `${clean}.wad`;
  }

  function rawFilenameFromUrl(url, fallback = "download") {
    try {
      const parsed = new URL(url, globalThis.location.href);
      const base = decodeURIComponent(parsed.pathname.split("/").pop() || "");
      return base || fallback;
    } catch (_error) {
      return fallback;
    }
  }

  function rawDirectoryNameFromUrl(url, fallback = "web-iwad") {
    try {
      const parsed = new URL(url, globalThis.location.href);
      const parts = parsed.pathname.split("/").filter(Boolean);
      return decodeURIComponent(parts.pop() || fallback);
    } catch (_error) {
      return fallback;
    }
  }

  function ensureDir(path) {
    const parts = path.split("/").filter(Boolean);
    let current = "";

    for (const part of parts) {
      current += `/${part}`;
      try {
        FS.mkdir(current);
      } catch (_error) {
      }
    }
  }

  function normalizedFetchUrl(url) {
    try {
      const parsed = new URL(url, globalThis.location.href);
      const current = new URL(globalThis.location.href);

      if (parsed.origin === current.origin) {
        return `${parsed.pathname}${parsed.search}${parsed.hash}`;
      }

      return parsed.href;
    } catch (_error) {
      return url;
    }
  }

  function isDirectoryUrl(url) {
    try {
      return new URL(url, globalThis.location.href).pathname.endsWith("/");
    } catch (_error) {
      return url.endsWith("/");
    }
  }

  function joinUrl(base, path) {
    const url = new URL(base, globalThis.location.href);
    if (!url.pathname.endsWith("/")) {
      url.pathname += "/";
    }

    for (const part of path.split("/")) {
      url.pathname += `${encodeURIComponent(part)}/`;
    }

    url.pathname = url.pathname.slice(0, -1);
    return normalizedFetchUrl(url.href);
  }

  function safeRelativePath(path) {
    if (typeof path !== "string") {
      throw new Error(`Invalid directory manifest path: ${path}`);
    }

    const clean = path.replace(/^\/+/, "");
    const parts = clean.split("/");

    if (!clean
        || clean.endsWith("/")
        || parts.some((part) => !part || part === "." || part === "..")) {
      throw new Error(`Invalid directory manifest path: ${path}`);
    }

    return parts.map((part) => part.replace(/[^A-Za-z0-9._^\\[\\]-]/g, "_")).join("/");
  }

  function normalizeDirectoryEntry(entry) {
    if (typeof entry === "string") {
      const path = safeRelativePath(entry);
      return { path, mountPath: path.toLowerCase() };
    }

    if (!entry || typeof entry !== "object") {
      throw new Error("Invalid directory manifest entry.");
    }

    const path = entry.path || entry.name || entry.file;
    const size = Number(entry.size);
    return {
      path: safeRelativePath(path),
      mountPath: safeRelativePath(path).toLowerCase(),
      size: Number.isFinite(size) && size >= 0 ? size : undefined,
    };
  }

  function xhrBytes(method, url, range) {
    const urls = Array.isArray(url) ? url : [url];
    let lastStatus = 0;
    let lastUrl = urls[0];

    for (const candidate of urls) {
      lastUrl = candidate;
      const xhr = new XMLHttpRequest();
      xhr.open(method, candidate, false);
      if (range) {
        xhr.setRequestHeader("Range", range);
      }
      if (method !== "HEAD" && xhr.overrideMimeType) {
        xhr.overrideMimeType("text/plain; charset=x-user-defined");
      }
      xhr.send(null);

      lastStatus = xhr.status;
      if (!(xhr.status >= 200 && xhr.status < 300 || xhr.status === 304)) {
        continue;
      }

      return xhr;
    }

    throw new Error(`HTTP ${lastStatus} while fetching ${lastUrl}`);
  }

  function xhrResponseBytes(xhr) {
    if (xhr.response instanceof ArrayBuffer) {
      return new Uint8Array(xhr.response);
    }

    if (ArrayBuffer.isView(xhr.response)) {
      return new Uint8Array(xhr.response.buffer, xhr.response.byteOffset, xhr.response.byteLength);
    }

    const text = xhr.responseText || "";
    const bytes = new Uint8Array(text.length);
    for (let i = 0; i < text.length; i++) {
      bytes[i] = text.charCodeAt(i) & 0xff;
    }
    return bytes;
  }

  function createLazyHttpFile(parent, name, url, knownSize) {
    const node = FS.createFile(parent, name, {}, true, false);
    const streamOps = { ...node.stream_ops };
    const chunks = [];
    const chunkSize = 32 * 1024;
    let size = knownSize;
    let rangeSupported = true;
    let fullFile = null;

    function loadMetadata() {
      if (size !== undefined) {
        return;
      }

      const xhr = xhrBytes("HEAD", url);
      const length = Number(xhr.getResponseHeader("Content-Length"));
      const ranges = xhr.getResponseHeader("Accept-Ranges");
      rangeSupported = ranges === "bytes";

      if (!Number.isFinite(length) || length < 0) {
        fullFile = xhrResponseBytes(xhrBytes("GET", url));
        size = fullFile.byteLength;
        rangeSupported = false;
        return;
      }

      size = length;
    }

    function readChunk(chunk) {
      loadMetadata();

      if (fullFile) {
        return fullFile.subarray(chunk * chunkSize, Math.min(size, (chunk + 1) * chunkSize));
      }

      if (!chunks[chunk]) {
        const start = chunk * chunkSize;
        const end = Math.min(size - 1, start + chunkSize - 1);
        const xhr = rangeSupported
          ? xhrBytes("GET", url, `bytes=${start}-${end}`)
          : xhrBytes("GET", url);
        const bytes = xhrResponseBytes(xhr);

        if (rangeSupported && xhr.status === 206) {
          chunks[chunk] = bytes;
        } else {
          fullFile = bytes;
          rangeSupported = false;
          size = fullFile.byteLength;
          return fullFile.subarray(start, Math.min(size, end + 1));
        }
      }

      return chunks[chunk];
    }

    Object.defineProperty(node, "usedBytes", {
      get() {
        loadMetadata();
        return size;
      },
      set(value) {
        size = value;
      },
    });

    streamOps.read = (_stream, buffer, offset, length, position) => {
      loadMetadata();
      if (position >= size) {
        return 0;
      }

      const bytesToRead = Math.min(length, size - position);
      let copied = 0;
      while (copied < bytesToRead) {
        const absolute = position + copied;
        const chunk = Math.floor(absolute / chunkSize);
        const chunkOffset = absolute % chunkSize;
        const data = readChunk(chunk);
        const available = Math.min(data.byteLength - chunkOffset, bytesToRead - copied);
        if (available <= 0) {
          throw new Error(`Could not read ${url} at byte ${absolute}`);
        }
        buffer.set(data.subarray(chunkOffset, chunkOffset + available), offset + copied);
        copied += available;
      }
      return copied;
    };

    streamOps.mmap = (_stream, length, position) => {
      const ptr = mmapAlloc(length);
      if (!ptr) {
        throw new FS.ErrnoError(48);
      }
      streamOps.read(_stream, HEAP8, ptr, length, position);
      return { ptr, allocated: true };
    };

    node.stream_ops = streamOps;
    return node;
  }

  function mountRemoteFile(root, file, url, size) {
    const path = `${root}/${file}`;
    const dir = path.split("/").slice(0, -1).join("/");
    const name = path.split("/").pop();
    ensureDir(dir);

    try {
      if (typeof FS.createLazyFile === "function") {
        FS.createLazyFile(dir, name, url, true, false);
        return;
      }
    } catch (_error) {
    }

    createLazyHttpFile(dir, name, url, size);
  }

  function rootWads() {
    if (!globalThis.FS) {
      return [];
    }
    return FS.readdir("/")
      .filter((name) => name.toLowerCase().endsWith(".wad"))
      .map((name) => `/${name}`);
  }

  function preferredWadPath(paths) {
    const lowerToPath = new Map(paths.map((path) => [path.slice(1).toLowerCase(), path]));
    for (const name of iwadNames) {
      if (lowerToPath.has(name)) {
        return lowerToPath.get(name);
      }
    }
    return paths[0] || null;
  }

  function setWadArgument(path) {
    const extraArgs = splitArgs(queryValue("args"));
    const args = ["-iwad", path, ...extraArgs];
    moduleObject.arguments = args;

    if (typeof arguments_ !== "undefined") {
      arguments_ = args;
    }
  }

  function validateWad(bytes, filename) {
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const name = filename || "WAD";

    if (data.byteLength < 12) {
      throw new Error(`${name} is too small to be a WAD file.`);
    }

    const magic = String.fromCharCode(data[0], data[1], data[2], data[3]);
    if (magic !== "IWAD" && magic !== "PWAD") {
      throw new Error(`${name} is not a valid WAD file. Expected an IWAD or PWAD header.`);
    }

    const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
    const lumpCount = view.getInt32(4, true);
    const directoryOffset = view.getInt32(8, true);

    if (lumpCount <= 0) {
      throw new Error(`${name} does not contain any WAD lumps.`);
    }

    if (directoryOffset < 12 || directoryOffset > data.byteLength) {
      throw new Error(`${name} has an invalid WAD directory offset.`);
    }

    const directorySize = lumpCount * 16;
    if (!Number.isSafeInteger(directorySize)
        || directorySize < 0
        || directoryOffset + directorySize > data.byteLength) {
      throw new Error(`${name} has a truncated or invalid WAD directory.`);
    }
  }

  function writeWad(filename, bytes) {
    validateWad(bytes, filename);

    const path = `/${sanitizeFilename(filename)}`;
    FS.writeFile(path, new Uint8Array(bytes));
    setWadArgument(path);
    setStatus(`Loaded ${path}`);
    return path;
  }

  function isZip(bytes) {
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    return data.byteLength >= 4
      && data[0] === 0x50
      && data[1] === 0x4b
      && (data[2] === 0x03 || data[2] === 0x05 || data[2] === 0x07)
      && (data[3] === 0x04 || data[3] === 0x06 || data[3] === 0x08);
  }

  function findZipEnd(data) {
    const minOffset = Math.max(0, data.byteLength - 0xffff - 22);

    for (let offset = data.byteLength - 22; offset >= minOffset; --offset) {
      if (data[offset] === 0x50
          && data[offset + 1] === 0x4b
          && data[offset + 2] === 0x05
          && data[offset + 3] === 0x06) {
        return offset;
      }
    }

    throw new Error("ZIP archive is missing its central directory.");
  }

  function validateZip(bytes, filename) {
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
    const end = findZipEnd(data);
    const entryCount = view.getUint16(end + 10, true);
    const directoryOffset = view.getUint32(end + 16, true);

    if (entryCount === 0xffff || directoryOffset === 0xffffffff) {
      throw new Error(`${filename} uses ZIP64, which is not supported by this loader yet.`);
    }
  }

  async function writeWadOrZip(filename, bytes) {
    if (!isZip(bytes)) {
      return writeWad(filename, bytes);
    }

    validateZip(bytes, filename);

    const path = `/${sanitizeFilename(filename, "web-iwad.zip")}`;
    FS.writeFile(path, new Uint8Array(bytes));
    setWadArgument(path);
    setStatus(`Loaded ${path}`);
    return path;
  }

  async function fetchDirectoryManifest(url) {
    const manifestUrl = joinUrl(url, "woof-pk3dir.json");
    const response = await fetch(manifestUrl);

    if (!response.ok) {
      throw new Error(`HTTP ${response.status} while fetching woof-pk3dir.json`);
    }

    const manifest = await response.json();
    const files = Array.isArray(manifest) ? manifest : manifest.files;

    if (!Array.isArray(files) || files.length === 0) {
      throw new Error("woof-pk3dir.json does not contain any files.");
    }

    return files;
  }

  async function listDirectory(url, seen = new Set(), prefix = "") {
    const indexUrl = normalizedFetchUrl(url);
    const absolute = new URL(indexUrl, globalThis.location.href).href;

    if (seen.has(absolute)) {
      return [];
    }
    seen.add(absolute);

    const response = await fetch(indexUrl);
    if (!response.ok) {
      throw new Error(`HTTP ${response.status} while listing ${url}`);
    }

    const html = await response.text();
    const document = new DOMParser().parseFromString(html, "text/html");
    const files = [];

    for (const link of document.querySelectorAll("a[href]")) {
      const href = link.getAttribute("href");
      if (!href || href.startsWith("?") || href.startsWith("#")) {
        continue;
      }

      const child = new URL(href, absolute);
      if (child.origin !== new URL(absolute).origin
          || !child.pathname.startsWith(new URL(absolute).pathname)
          || child.pathname === new URL(absolute).pathname) {
        continue;
      }

      const relative = decodeURIComponent(
        child.pathname.slice(new URL(absolute).pathname.length)
      );

      if (relative === "../" || relative.startsWith("../")) {
        continue;
      }

      if (child.pathname.endsWith("/")) {
        files.push(...await listDirectory(child.href, seen, `${prefix}${relative}`));
      } else {
        files.push(`${prefix}${relative}`);
      }
    }

    return files;
  }

  async function directoryFiles(url) {
    try {
      return await fetchDirectoryManifest(url);
    } catch (manifestError) {
      console.warn(manifestError.message);
      const files = await listDirectory(url);
      if (files.length === 0) {
        throw new Error(
          `${url} does not expose a directory listing. Add woof-pk3dir.json with a files array.`
        );
      }
      return files;
    }
  }

  async function loadDirectory(url) {
    const files = (await directoryFiles(url)).map(normalizeDirectoryEntry);
    const root = `/${sanitizeFilename(rawDirectoryNameFromUrl(url), "web-iwad").replace(/\.[A-Za-z0-9]+$/, "")}`;

    ensureDir(root);

    updateLoading("Mounting directory...", 0, files.length, "items");
    for (let i = 0; i < files.length; i++) {
      const file = files[i];
      const urls = [
        joinUrl(url, file.path),
        joinUrl(url, file.mountPath),
      ].filter((candidate, index, all) => all.indexOf(candidate) === index);
      mountRemoteFile(root, file.mountPath, urls, file.size);
      updateLoading("Mounting directory...", i + 1, files.length, "items");
    }

    updateLoading("Mounted directory.", files.length, files.length, "items");
    setWadArgument(root);
    setStatus(`Mounted ${root}`);
    return root;
  }

  async function readResponseBytes(response, label) {
    const total = Number(response.headers.get("content-length")) || 0;

    if (!response.body || !response.body.getReader) {
      const bytes = await response.arrayBuffer();
      updateLoading(label, bytes.byteLength, total || bytes.byteLength);
      return bytes;
    }

    const reader = response.body.getReader();
    const chunks = [];
    let loaded = 0;

    while (true) {
      const { done, value } = await reader.read();
      if (done) {
        break;
      }

      chunks.push(value);
      loaded += value.byteLength;
      updateLoading(label, loaded, total);
    }

    const bytes = new Uint8Array(loaded);
    let offset = 0;
    for (const chunk of chunks) {
      bytes.set(chunk, offset);
      offset += chunk.byteLength;
    }

    return bytes.buffer;
  }

  function readFileBytes(file, label) {
    return new Promise((resolve, reject) => {
      const reader = new FileReader();

      reader.addEventListener("progress", (event) => {
        updateLoading(label, event.loaded, event.lengthComputable ? event.total : file.size);
      });
      reader.addEventListener("load", () => {
        updateLoading(label, file.size, file.size);
        resolve(reader.result);
      });
      reader.addEventListener("error", () => reject(reader.error || new Error("Could not read file")));

      updateLoading(label, 0, file.size);
      reader.readAsArrayBuffer(file);
    });
  }

  async function loadUrl(url) {
    if (!url.trim()) {
      throw new Error("Enter a WAD URL first.");
    }

    if (isDirectoryUrl(url)) {
      return loadDirectory(url);
    }

    updateLoading("Downloading file...", 0, 0);
    const fetchUrl = normalizedFetchUrl(url);
    const response = await fetch(fetchUrl);
    if (!response.ok) {
      throw new Error(`HTTP ${response.status} while fetching file`);
    }
    const bytes = await readResponseBytes(response, "Downloading file...");
    return writeWadOrZip(rawFilenameFromUrl(response.url || url, "download.wad"), bytes);
  }

  async function loadFile(file) {
    const bytes = await readFileBytes(file, "Reading file...");
    return writeWadOrZip(file.name, bytes);
  }

  async function prepareSoundFont() {
    const querySoundFont = soundFontUrlFromQuery();
    const sf2Urls = querySoundFont
      ? [querySoundFont]
      : ["soundfonts/TimGM6mb.sf2", "soundfont.sf2"];

    for (const sf2Url of sf2Urls) {
      try {
        const response = await fetch(normalizedFetchUrl(sf2Url));
        if (!response.ok) {
          throw new Error(`HTTP ${response.status} while fetching SoundFont`);
        }

        const bytes = await readResponseBytes(response, "Loading SoundFont...");
        ensureDir("/libsdl/woof");
        FS.writeFile("/libsdl/woof/soundfont.sf2", new Uint8Array(bytes));
        setStatus("Loaded /libsdl/woof/soundfont.sf2");
        return;
      } catch (error) {
        if (querySoundFont) {
          console.warn(error.message);
        }
      }
    }
  }

  function showDialog(message) {
    if (moduleObject.hideLoading) {
      moduleObject.hideLoading();
    }

    const dialog = document.getElementById("wad-dialog");
    const fileInput = document.getElementById("wad-file");
    const urlInput = document.getElementById("wad-url");
    const urlButton = document.getElementById("wad-url-load");
    const messageBox = document.getElementById("wad-message");

    if (!dialog || !fileInput || !urlInput || !urlButton || !messageBox) {
      throw new Error("WAD loader dialog is missing from the page");
    }

    const queryWad = wadUrlFromQuery();
    if (queryWad) {
      urlInput.value = queryWad;
    }
    messageBox.textContent = message || "";
    dialog.hidden = false;
    fileInput.focus();

    function showLoadError(error, suffix = "") {
      if (moduleObject.hideLoading) {
        moduleObject.hideLoading();
      }
      dialog.hidden = false;
      messageBox.textContent = `${error.message || String(error)}${suffix}`;
    }

    return new Promise((resolve) => {
      fileInput.addEventListener("change", async () => {
        const file = fileInput.files && fileInput.files[0];
        if (!file) {
          return;
        }
        try {
          await loadFile(file);
          dialog.hidden = true;
          resolve();
        } catch (error) {
          showLoadError(error);
        }
      });

      urlButton.addEventListener("click", async () => {
        const url = urlInput.value.trim();
        if (!url) {
          messageBox.textContent = "Enter a WAD URL first.";
          return;
        }
        try {
          await loadUrl(url);
          dialog.hidden = true;
          resolve();
        } catch (error) {
          showLoadError(
            error,
            ". If this is a cross-origin URL, the host must allow browser fetches."
          );
        }
      });
    });
  }

  async function prepareWad() {
    const existing = preferredWadPath(rootWads());
    if (existing) {
      try {
        validateWad(FS.readFile(existing), existing);
        setWadArgument(existing);
        return;
      } catch (error) {
        await showDialog(`${error.message} Choose another IWAD to start Woof.`);
        return;
      }
    }

    const queryWad = wadUrlFromQuery();
    if (queryWad) {
      try {
        await loadUrl(queryWad);
        return;
      } catch (error) {
        await showDialog(
          `${error.message}. You can upload a local WAD instead, or use a URL that allows CORS.`
        );
        return;
      }
    }

    await showDialog("Choose an IWAD to start Woof.");
  }

  moduleObject.preRun = moduleObject.preRun || [];
  moduleObject.preRun.push(() => {
    addRunDependency("woof-wad-loader");
    prepareWad()
      .then(() => prepareSoundFont())
      .then(() => {
        updateLoading("Starting engine...", 0.98, 1);
        try {
          moduleObject.setStatus?.("Starting engine...");
        } catch (error) {
          console.warn(error);
        }
      })
      .catch((error) => showDialog(error.message))
      .finally(() => removeRunDependency("woof-wad-loader"));
  });
})();

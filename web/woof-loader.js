(function () {
  const moduleObject = globalThis.Module || (globalThis.Module = {});
  const previousOnRuntimeInitialized = moduleObject.onRuntimeInitialized;

  moduleObject.noInitialRun = true;
  moduleObject.onRuntimeInitialized = function () {
    if (previousOnRuntimeInitialized) {
      previousOnRuntimeInitialized.call(this);
    }

    try {
      callMain(moduleObject.arguments || []);
      requestAnimationFrame(() => {
        if (moduleObject.showPlayOverlay) {
          moduleObject.showPlayOverlay();
        }
      });
    } catch (error) {
      if (moduleObject.showFatalError) {
        moduleObject.showFatalError(error.message || String(error));
      }
      throw error;
    }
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

  function updateLoading(label, loaded, total) {
    if (moduleObject.updateLoading) {
      moduleObject.updateLoading(label, loaded, total);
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

  function sanitizeFilename(name) {
    const fallback = "web-iwad.wad";
    const base = (name || fallback).split(/[\\/]/).pop() || fallback;
    const clean = base.replace(/[^A-Za-z0-9._-]/g, "_");
    return clean.toLowerCase().endsWith(".wad") ? clean : `${clean}.wad`;
  }

  function filenameFromUrl(url) {
    try {
      const parsed = new URL(url, globalThis.location.href);
      return sanitizeFilename(decodeURIComponent(parsed.pathname.split("/").pop() || ""));
    } catch (_error) {
      return "web-iwad.wad";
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

    updateLoading("Downloading WAD...", 0, 0);
    const fetchUrl = normalizedFetchUrl(url);
    const response = await fetch(fetchUrl);
    if (!response.ok) {
      throw new Error(`HTTP ${response.status} while fetching WAD`);
    }
    const bytes = await readResponseBytes(response, "Downloading WAD...");
    return writeWad(filenameFromUrl(response.url || url), bytes);
  }

  async function loadFile(file) {
    const bytes = await readFileBytes(file, "Reading WAD...");
    return writeWad(file.name, bytes);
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
      .catch((error) => showDialog(error.message))
      .finally(() => removeRunDependency("woof-wad-loader"));
  });
})();

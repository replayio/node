const { StringPrototypeStartsWith } = primordials;

const crypto = require("crypto");
const fs = require("fs");
const path = require("path");
const { fileURLToPath } = require("url");
const { assert, log } = require("internal/recordreplay/utils");

// Scripts come from the runtime's script registration, which happens at the
// same points when recording and replaying, rather than from
// Debugger.scriptParsed: Replay's own inspector session leaves the Debugger
// domain disabled, so V8's debugger stays inactive unless the user attaches one.
const getSourceMappedScripts = process.recordreplay._getSourceMappedScripts;
const { parse: parseURL } = internalBinding("url");

// The replay asks for map URLs with events disallowed, where nothing may run
// the program's code or make a call the recording didn't: the URL is resolved
// without the program's URL class, exceptions or the current directory. A map
// URL relative to a script without a URL it can resolve against has no URL.
function getSourceMapInfo({ url: sourceURL, sourceMapURL }) {
  const resolvedURL =
    (sourceURL && parseURL(sourceMapURL, sourceURL, false)) ||
    parseURL(sourceMapURL, undefined, false);
  return resolvedURL ? { sourceURL, sourceMapURL: resolvedURL } : undefined;
}

function getSourceMapURL(sourceId) {
  // Only the script asked for: an id the binding can't read gets every script,
  // and reading past an own element would consult the program's prototypes.
  const scripts = getSourceMappedScripts(+sourceId);
  if (scripts.length !== 1 || scripts[0].scriptId !== sourceId) {
    return undefined;
  }
  return getSourceMapInfo(scripts[0])?.sourceMapURL;
}

function processSourceMaps() {
  // This runs at exit when recording, after the program may have replaced or
  // deleted the builtins an iteration would call, as node's own tests do.
  const scripts = getSourceMappedScripts();
  for (let i = 0; i < scripts.length; i++) {
    const script = scripts[i];
    // Only source maps of files are collected (see processSourceMap).
    if (!StringPrototypeStartsWith(script.url, "file://")) {
      continue;
    }
    const info = getSourceMapInfo(script);
    if (info) {
      processSourceMap(info.sourceURL, info.sourceMapURL);
    }
  }
}

function processSourceMap(sourceURL, sourceMapURL) {
  if (!sourceURL?.startsWith("file://") || !sourceMapURL.startsWith("file://")) {
    return;
  }

  const sourcePath = fileURLToPath(sourceURL);
  let script;
  try {
    script = fs.readFileSync(sourcePath, "utf8");
  } catch (err) {
    log(`Failed to read source ${sourcePath}: ${err.message}`);
  }
  if (!script) {
    return;
  }

  const sourceMapPath = fileURLToPath(sourceMapURL);
  let sourceMap;
  try {
    sourceMap = fs.readFileSync(sourceMapPath, "utf8");
  } catch (err) {
    log(`Failed to read sourcemap ${sourceMapPath}: ${err.message}`);
  }
  if (!sourceMap) {
    return;
  }

  const recordingId = process.recordreplay.recordingId();
  const id = String(Math.floor(Math.random() * 10000000000));
  const name = `sourcemap-${id}.map`;
  const path = writeToRecordingDirectory(name, sourceMap);
  addRecordingEvent({
    kind: "sourcemapAdded",
    path,
    recordingId,
    id,
    url: sourceMapURL,
    baseURL: sourceMapURL,
    targetContentHash: makeAPIHash(script),
    targetURLHash: makeAPIHash(sourceURL),
    targetMapURLHash: makeAPIHash(sourceMapURL),
  });

  const { sources } = collectUnresolvedSourceMapResources(sourceMap, sourceMapURL);

  for (const { offset, url } of sources) {
    const sourcePath = fileURLToPath(url);
    let sourceContent;
    try {
      sourceContent = fs.readFileSync(sourcePath, "utf8");
    } catch (err) {
      log(`Failed to read original source ${sourcePath}: ${err.message}`);
      continue;
    }
    const sourceId = String(Math.floor(Math.random() * 10000000000));
    const name = `original-source-${id}-${sourceId}`;
    const path = writeToRecordingDirectory(name, sourceContent);
    addRecordingEvent({
      kind: "originalSourceAdded",
      path,
      recordingId,
      parentId: id,
      parentOffset: offset,
    });
  }
}

function makeAPIHash(content) {
  assert(typeof content === "string");
  return "sha256:" + crypto.createHash('sha256').update(content).digest('hex');
}

function getRecordingDirectory() {
  // see matching logic in recordreplay::InitializeRecordingEvents() in the backend,
  // in getRecordingDirectory() in gecko-dev and in getDirectory() in the recordings cli
  const recordingDir = process.env["RECORD_REPLAY_DIRECTORY"];
  if (recordingDir) {
    return recordingDir;
  }
  const homeDir = process.env["HOME"] || process.env["USERPROFILE"];
  if (!homeDir) {
    log("NoRecordingDirectory");
    return undefined;
  }
  return path.join(homeDir, ".replay");
}

function addRecordingEvent(event) {
  const recordingDir = getRecordingDirectory();
  if (!recordingDir) {
    return;
  }
  const filepath = path.join(recordingDir, "recordings.log");
  fs.appendFileSync(filepath, JSON.stringify(event) + "\n");
}

function writeToRecordingDirectory(filename, contents) {
  const recordingDir = getRecordingDirectory();
  if (!recordingDir) {
    return;
  }
  try {
    fs.mkdirSync(recordingDir);
  } catch {}
  const filepath = path.join(recordingDir, filename);
  fs.writeFileSync(filepath, contents);
  return filepath;
}

function collectUnresolvedSourceMapResources(mapText, mapURL) {
  let obj;
  try {
    obj = JSON.parse(mapText);
    if (typeof obj !== "object" || !obj) {
      return {
        sources: [],
      };
    }
  } catch (err) {
    log(`Exception parsing sourcemap JSON (${mapURL})`);
    return {
      sources: [],
    };
  }

  function logError(msg) {
    log(`${msg} (${mapURL}:${sourceOffset})`);
  }

  const unresolvedSources = [];
  let sourceOffset = 0;

  if (obj.version !== 3) {
    logError("Invalid sourcemap version");
    return {
      sources: [],
    };
  }

  if (obj.sources != null) {
    const { sourceRoot, sources, sourcesContent } = obj;

    if (Array.isArray(sources)) {
      for (let i = 0; i < sources.length; i++) {
        const offset = sourceOffset++;

        if (
          !Array.isArray(sourcesContent) ||
          typeof sourcesContent[i] !== "string"
        ) {
          let url = sources[i];
          if (typeof sourceRoot === "string" && sourceRoot) {
            url = sourceRoot.replace(/\/?/, "/") + url;
          }
          let sourceURL;
          try {
            sourceURL = new URL(url, mapURL).toString();
          } catch {
            logError("Unable to compute original source URL: " + url);
            continue;
          }
          if(!sourceURL.startsWith("file://")) {
            continue;
          }

          unresolvedSources.push({
            offset,
            url: sourceURL,
          });
        }
      }
    } else {
      logError("Invalid sourcemap source list");
    }
  }

  return {
    sources: unresolvedSources,
  };
}

module.exports = {
  processSourceMaps,
  getSourceMapURL,
};

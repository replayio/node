'use strict';

// Methods for interacting with the record/replay driver.

const {
  ArrayPrototypeFind,
  ArrayPrototypeFindIndex,
  ArrayPrototypePush,
  SafeMap,
} = primordials;
const {
  initMessages,
  sendMessage,
} = require("internal/recordreplay/message");
const {
  remoteObjectToProtocolValue,
  clearPauseDataCallback,
  protocolIdToRemoteObject,
} = require("internal/recordreplay/object");
const {
  createProtocolObject,
  createProtocolFrame,
  createProtocolLocation,
  createProtocolScope,
} = require("internal/recordreplay/preview");
const {
  processSourceMaps,
  getSourceMapURL
} = require("internal/recordreplay/sourcemap");
const { assert, log } = require("internal/recordreplay/utils");
const {
  Target_getCurrentNetworkRequestEvent,
  Target_getCurrentNetworkStreamData,
} = require("internal/recordreplay/network");

function initializeRecordReplay() {
  if (process.recordreplay) {
    initMessages();
    process.recordreplay._setCommandCallback(commandCallback);
    process.recordreplay._setClearPauseDataCallback(clearPauseDataCallback);
    process.on("exit", processSourceMaps);
    // Replay's session connects when a command first needs it, normally only
    // when replaying, as in Chromium, and node doesn't count it as an attached
    // inspector (Agent::IsActive). Its domains stay disabled: the replay's
    // commands don't need them, and an enabled Debugger domain would make V8's
    // debugger active (see Runtime_DebugAsyncFunctionSuspended). A debugger
    // the user attaches enables it through its own session, at the same point
    // in the replay.
  }
}

const CommandCallbacks = {
  "Target.evaluatePrivileged": Target_evaluatePrivileged,
  "Target.getCurrentMessageContents": Target_getCurrentMessageContents,
  "Target.getCurrentNetworkRequestEvent": Target_getCurrentNetworkRequestEvent,
  "Target.getCurrentNetworkStreamData": Target_getCurrentNetworkStreamData,
  "Target.getSourceMapURL": Target_getSourceMapURL,
  "Target.getStepOffsets": Target_getStepOffsets,
  "Target.topFrameLocation": Target_topFrameLocation,
  "Pause.evaluateInFrame": Pause_evaluateInFrame,
  "Pause.evaluateInGlobal": Pause_evaluateInGlobal,
  "Pause.getAllFrames": Pause_getAllFrames,
  "Pause.getExceptionValue": Pause_getExceptionValue,
  "Pause.getObjectPreview": Pause_getObjectPreview,
  "Pause.getObjectProperty": Pause_getObjectProperty,
  "Pause.getScope": Pause_getScope,
};

function commandCallback(method, params) {
  if (!CommandCallbacks[method]) {
    log(`Missing command callback: ${method}`);
    return {};
  }

  try {
    return CommandCallbacks[method](params);
  } catch (e) {
    log(`Error: Command exception ${method} ${e}`);
    return {};
  }
}

function Target_evaluatePrivileged({ expression }) {
  const result = eval(expression);
  return { result };
}

// Levels of console messages by the node console method that reported them
// (the caller of onConsoleMessage), as V8's console reports those methods.
// Other methods are "info".
const consoleMethodLevels = new SafeMap([
  ["info", "info"],
  ["warn", "warning"],
  ["error", "error"],
]);

function Target_getCurrentMessageContents() {
  // We could be getting the contents of either an error object that was reported
  // to the driver via C++, or a console API call that node's console reported
  // from onConsoleMessage (lib/internal/console/constructor.js).
  const error = process.recordreplay._getCurrentError();

  if (error) {
    const { message, filename, line, column, scriptId } = error;
    return {
      source: "PageError",
      level: "error",
      text: message,
      url: filename,
      sourceId: scriptId ? `${scriptId}` : undefined,
      line,
      column,
    };
  }

  // The message arguments are the this value of the onConsoleMessage frame.
  // The replay collects this with events disallowed, so it uses primordials
  // rather than array methods the program could have replaced.
  const { callFrames } = sendMessage("Debugger.getCallFrames");
  const consoleMessageIndex = ArrayPrototypeFindIndex(
    callFrames,
    frame => frame.functionName == "onConsoleMessage"
  );
  assert(consoleMessageIndex >= 0);
  const consoleMessageFrame = callFrames[consoleMessageIndex];
  assert(consoleMessageFrame.this.type == "object");
  assert(consoleMessageFrame.this.className == "Array");
  const argumentsId = consoleMessageFrame.this.objectId;

  const consoleMethod = callFrames[consoleMessageIndex + 1].functionName;

  // Get the properties of the message arguments array.
  const argumentsProperties = sendMessage("Runtime.getProperties", {
    objectId: argumentsId,
    ownProperties: true,
    generatePreview: false,
  }).result;

  // Get the protocol representation of the message arguments.
  const argumentValues = [];
  for (let i = 0;; i++) {
    const property = ArrayPrototypeFind(
      argumentsProperties,
      prop => prop.name == `${i}`
    );
    if (!property) {
      break;
    }
    ArrayPrototypePush(argumentValues, remoteObjectToProtocolValue(property.value));
  }

  const level = consoleMethodLevels.get(consoleMethod) || "info";

  // The linker takes the message's location from its own stack.
  return {
    source: "ConsoleAPI",
    level,
    text: "",
    argumentValues,
  };
}

function Target_getSourceMapURL({ sourceId }) {
  const url = getSourceMapURL(sourceId);
  return { url, baseUrl: url };
}

function Target_getStepOffsets() {
  // CDP does not distinguish between steps and breakpoints.
  return {};
}

function Target_topFrameLocation() {
  // Instead of asking for the locations of all frames initially, see if we can
  // find a frame that isn't being ignored near the top, so we don't have to walk
  // the entire stack.
  const InitialMaxFrames = 10;
  const { frameLocations } = sendMessage("Debugger.getFrameLocations", { maxFrames: InitialMaxFrames });

  for (const location of frameLocations) {
    if (!process.recordreplay._ignoreScript(location.scriptId)) {
      return { location: createProtocolLocation(location)[0] };
    }
  }

  if (frameLocations.length == InitialMaxFrames) {
    const { frameLocations: allFrameLocations } = sendMessage("Debugger.getFrameLocations");
    for (const location of allFrameLocations) {
      if (!process.recordreplay._ignoreScript(location.scriptId)) {
        return { location: createProtocolLocation(location)[0] };
      }
    }
  }

  return {};
}

// Get the raw call frames on the stack, eliding ones in scripts we are ignoring.
function getStackFrames() {
  const { callFrames } = sendMessage("Debugger.getCallFrames");

  const frames = [];
  for (const frame of callFrames) {
    if (!process.recordreplay._ignoreScript(frame.location.scriptId)) {
      frames.push(frame);
    }
  }
  return frames;
}

// Build a protocol Result object from a result/exceptionDetails CDP rval.
function buildProtocolResult({ result, exceptionDetails }) {
  const value = remoteObjectToProtocolValue(result);
  const protocolResult = { data: {} };

  if (exceptionDetails) {
    protocolResult.exception = value;
  } else {
    protocolResult.returned = value;
  }
  return { result: protocolResult };
}

function Pause_evaluateInFrame({ frameId, expression }) {
  const frames = getStackFrames();
  const index = +frameId;
  assert(index < frames.length);
  const frame = frames[index];

  const rv = doEvaluation();
  return buildProtocolResult(rv);

  function doEvaluation() {
    // In order to do the evaluation in the right frame, the same number of
    // frames need to be on V8's stack when we do the evaluation as when we got
    // the stack frames in the first place. The debugger agent extracts a frame
    // index from the ID it is given and uses that to walk the stack to the
    // frame where it will do the evaluation (see DebugStackTraceIterator).
    return sendMessage(
      "Debugger.evaluateOnCallFrame",
      {
        callFrameId: frame.callFrameId,
        expression,
      }
    );
  }
}

function Pause_evaluateInGlobal({ expression }) {
  const rv = sendMessage("Runtime.evaluate", { expression });
  return buildProtocolResult(rv);
}

function Pause_getAllFrames() {
  const frames = getStackFrames().map((frame, index) => {
    // Use our own IDs for frames.
    const id = (index++).toString();
    return createProtocolFrame(id, frame);
  });

  return {
    frames: frames.map(f => f.frameId),
    data: { frames },
  };
}

function Pause_getExceptionValue() {
  const { exception } = sendMessage("Debugger.getPendingException", {});
  if (!exception) {
    return { data: {} };
  }
  return { exception: remoteObjectToProtocolValue(exception), data: {} };
}

function Pause_getObjectPreview({ object, level = "full" }) {
  const objectData = createProtocolObject(object, level);
  return { data: { objects: [objectData] } };
}

function Pause_getObjectProperty({ object, name }) {
  const obj = protocolIdToRemoteObject(object);
  const rv = sendMessage(
    "Runtime.callFunctionOn",
    {
      functionDeclaration: `function() { return this["${name}"] }`,
      objectId: obj.objectId,
    }
  );
  return buildProtocolResult(rv);
}

function Pause_getScope({ scope }) {
  const scopeData = createProtocolScope(scope);
  return { data: { scopes: [scopeData] } };
}

module.exports = {
  initializeRecordReplay,
};

// Interface for sending/receiving CDP messages.

const { log, assert } = require("internal/recordreplay/utils");

function initMessages() {
  process.recordreplay._setCDPMessageCallback(messageCallback);
}

let gNextMessageId = 1;

let gCurrentMessageId;
let gCurrentMessageResult;

function sendMessage(method, params) {
  const id = gNextMessageId++;
  gCurrentMessageId = id;
  process.recordreplay._sendCDPMessage(JSON.stringify({ method, params, id }));
  gCurrentMessageId = undefined;
  return gCurrentMessageResult;
}

function messageCallback(message) {
  try {
    message = JSON.parse(message);

    // The session enables no domain, so it only gets responses.
    assert(message.id == gCurrentMessageId);
    gCurrentMessageResult = message.result;
  } catch (e) {
    log(`Message callback exception: ${e}`);
  }
}

module.exports = {
  initMessages,
  sendMessage,
};

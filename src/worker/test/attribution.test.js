import { test, describe } from "node:test";
import assert from "node:assert/strict";
import { checkSourceAttribution } from "../attribution.js";

describe("checkSourceAttribution", () => {
  test("direct upload omits both relay fields", () => {
    assert.deepEqual(
      checkSourceAttribution({ requesterRole: "car" }),
      { ok: true, sourceDeviceId: null, contentKeyDeviceId: null },
    );
  });

  test("authorized gateway binds attribution and decryption to one car", () => {
    assert.deepEqual(
      checkSourceAttribution({
        requesterRole: "gateway",
        sourceDeviceId: "car-1",
        contentKeyDeviceId: "car-1",
        sourceRole: "car",
        sourceAuthorized: true,
      }),
      { ok: true, sourceDeviceId: "car-1", contentKeyDeviceId: "car-1" },
    );
  });

  for (const [name, input] of [
    ["source field without content-key field", {
      requesterRole: "gateway", sourceDeviceId: "car-1", sourceRole: "car", sourceAuthorized: true,
    }],
    ["content-key field without source field", {
      requesterRole: "gateway", contentKeyDeviceId: "car-1", sourceRole: "car", sourceAuthorized: true,
    }],
    ["different source and content-key cars", {
      requesterRole: "gateway", sourceDeviceId: "car-1", contentKeyDeviceId: "car-2",
      sourceRole: "car", sourceAuthorized: true,
    }],
    ["non-gateway relay", {
      requesterRole: "car", sourceDeviceId: "car-1", contentKeyDeviceId: "car-1",
      sourceRole: "car", sourceAuthorized: true,
    }],
    ["unknown source", {
      requesterRole: "gateway", sourceDeviceId: "ghost", contentKeyDeviceId: "ghost",
      sourceRole: null, sourceAuthorized: true,
    }],
    ["gateway used as source", {
      requesterRole: "gateway", sourceDeviceId: "gateway-2", contentKeyDeviceId: "gateway-2",
      sourceRole: "gateway", sourceAuthorized: true,
    }],
    ["car not assigned to this gateway", {
      requesterRole: "gateway", sourceDeviceId: "car-1", contentKeyDeviceId: "car-1",
      sourceRole: "car", sourceAuthorized: false,
    }],
  ]) {
    test(`rejects ${name}`, () => {
      assert.equal(checkSourceAttribution(input).ok, false);
    });
  }
});

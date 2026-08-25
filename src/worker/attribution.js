// Pure attribution-check helper for the ESP-NOW gateway relay.
//
// A gateway relay must name the same source car for both attribution and
// decryption, and that exact gateway/source pair must have been provisioned.
// Keeping these choices inseparable prevents a gateway from writing rows under
// one car identity while decrypting the object with another car's key.

export function checkSourceAttribution({
  requesterRole,
  sourceDeviceId,
  contentKeyDeviceId,
  sourceRole,
  sourceAuthorized = false,
}) {
  const hasSource = typeof sourceDeviceId === "string" && sourceDeviceId.length > 0;
  const hasContentKey = typeof contentKeyDeviceId === "string" && contentKeyDeviceId.length > 0;

  if (!hasSource && !hasContentKey) {
    return { ok: true, sourceDeviceId: null, contentKeyDeviceId: null };
  }

  if (!hasSource || !hasContentKey) {
    return {
      ok: false,
      error: "gateway relay requires both source_device_id and content_key_device_id",
    };
  }

  if (requesterRole !== "gateway") {
    return { ok: false, error: "relay attribution requires an authenticated gateway device" };
  }

  if (sourceDeviceId !== contentKeyDeviceId) {
    return {
      ok: false,
      error: "source_device_id and content_key_device_id must name the same car",
    };
  }

  if (sourceRole !== "car") {
    return { ok: false, error: `source device is not a provisioned car: ${sourceDeviceId}` };
  }

  if (!sourceAuthorized) {
    return {
      ok: false,
      error: `gateway is not authorized for source device: ${sourceDeviceId}`,
    };
  }

  return { ok: true, sourceDeviceId, contentKeyDeviceId };
}

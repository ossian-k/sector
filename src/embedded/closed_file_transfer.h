#pragma once

#include <stdint.h>

#include "espnow_link.h"

// Pure protocol state: SD reads/writes remain the caller's responsibility.
// Keeping it allocation-free makes all gap/duplicate/credit behavior native
// testable without a radio or a card.
enum class ClosedFileTransferResult : uint8_t {
    accepted,
    duplicate,
    future_gap,
    stale_handle,
    invalid,
};

class ClosedFileSender {
public:
    void reset();
    void start(const ClosedFileBeginFrame &begin);
    bool onBeginAck(const ClosedFileBeginAckFrame &ack);
    bool canSend() const;
    uint32_t nextOffset() const;
    uint16_t handle() const;
    uint8_t credits() const;
    bool makeData(const uint8_t *bytes, uint8_t length, uint8_t flags, ClosedFileDataFrame &out);
    bool cancelData(const ClosedFileDataFrame &data);
    bool onProgressAck(const ClosedFileProgressAckFrame &ack);
    bool onRestart(const ClosedFileRestartFrame &restart);
    bool onStoredAck(const ClosedFileStoredAckFrame &ack);
    bool isStored() const;
    uint32_t ackedOffset() const;

private:
    ClosedFileBeginFrame begin_ = {};
    uint16_t handle_ = 0;
    uint32_t ackedOffset_ = 0;
    uint32_t nextOffset_ = 0;
    uint8_t creditWindow_ = 0;
    uint32_t outstandingEnds_[CLOSED_FILE_SENDER_WINDOW_MAX] = {};
    uint8_t outstandingHead_ = 0;
    uint8_t outstandingCount_ = 0;
    bool started_ = false;
    bool stored_ = false;

    void restartNegotiation(uint32_t retainedOffset);
};

class ClosedFileReceiver {
public:
    void reset();
    // `retainedOffset` must be the real durable .part length, not sidecar
    // intent. Returns the ACK a gateway sends after creating/recovering a
    // session with its newly-assigned handle.
    ClosedFileBeginAckFrame acceptBegin(const ClosedFileBeginFrame &begin, uint16_t handle,
                                        uint32_t retainedOffset, uint8_t credits,
                                        uint8_t status = 0);
    // Classification is deliberately side-effect free. The gateway must
    // durably append accepted bytes before calling commitData(); otherwise a
    // failed SD write could advance the ACK cursor past bytes not on the card.
    ClosedFileTransferResult acceptData(const ClosedFileDataFrame &data);
    bool commitData(const ClosedFileDataFrame &data);
    ClosedFileProgressAckFrame progressAck(uint8_t credits = 0, uint8_t status = 0) const;
    bool acceptsComplete(const ClosedFileCompleteFrame &complete) const;
    uint32_t retainedOffset() const;
    uint16_t handle() const;

private:
    uint8_t fileId_[CLOSED_FILE_ID_BYTES] = {};
    uint16_t handle_ = 0;
    uint32_t retainedOffset_ = 0;
    uint32_t totalSize_ = 0;
    bool active_ = false;
};

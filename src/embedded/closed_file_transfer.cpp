#include "closed_file_transfer.h"

#include <string.h>

void ClosedFileSender::reset() { *this = ClosedFileSender(); }

void ClosedFileSender::start(const ClosedFileBeginFrame &begin) {
    begin_ = begin;
    started_ = true;
    stored_ = false;
    restartNegotiation(0);
}

void ClosedFileSender::restartNegotiation(uint32_t retainedOffset) {
    handle_ = 0;
    ackedOffset_ = retainedOffset;
    nextOffset_ = retainedOffset;
    creditWindow_ = 0;
    outstandingHead_ = 0;
    outstandingCount_ = 0;
}

bool ClosedFileSender::onBeginAck(const ClosedFileBeginAckFrame &ack) {
    if (!started_ || memcmp(begin_.fileId, ack.fileId, CLOSED_FILE_ID_BYTES) != 0 ||
        ack.handle == 0 || handle_ != 0 || ack.retainedOffset > begin_.size) return false;
    handle_ = ack.handle;
    ackedOffset_ = ack.retainedOffset;
    nextOffset_ = ack.retainedOffset;
    creditWindow_ = ack.credits <= CLOSED_FILE_SENDER_WINDOW_MAX
        ? ack.credits : CLOSED_FILE_SENDER_WINDOW_MAX;
    outstandingHead_ = 0;
    outstandingCount_ = 0;
    return true;
}

bool ClosedFileSender::canSend() const {
    return started_ && !stored_ && handle_ != 0 &&
           outstandingCount_ < creditWindow_ && nextOffset_ < begin_.size;
}
uint32_t ClosedFileSender::nextOffset() const { return nextOffset_; }
uint16_t ClosedFileSender::handle() const { return handle_; }
uint8_t ClosedFileSender::credits() const {
    return creditWindow_ > outstandingCount_ ? creditWindow_ - outstandingCount_ : 0;
}
uint32_t ClosedFileSender::ackedOffset() const { return ackedOffset_; }

bool ClosedFileSender::makeData(const uint8_t *bytes, uint8_t length, uint8_t flags, ClosedFileDataFrame &out) {
    if (!canSend() || !bytes || length == 0 || length > CLOSED_FILE_DATA_BYTES ||
        length > begin_.size - nextOffset_) return false;
    out.handle = handle_;
    out.offset = nextOffset_;
    out.length = length;
    out.flags = flags;
    out.data = bytes;
    nextOffset_ += length;
    const uint8_t tail = static_cast<uint8_t>((outstandingHead_ + outstandingCount_) %
                                               CLOSED_FILE_SENDER_WINDOW_MAX);
    outstandingEnds_[tail] = nextOffset_;
    ++outstandingCount_;
    return true;
}

bool ClosedFileSender::cancelData(const ClosedFileDataFrame &data) {
    if (outstandingCount_ == 0 || data.handle != handle_ ||
        data.offset + data.length != nextOffset_) return false;
    const uint8_t tail = static_cast<uint8_t>((outstandingHead_ + outstandingCount_ - 1) %
                                               CLOSED_FILE_SENDER_WINDOW_MAX);
    if (outstandingEnds_[tail] != nextOffset_) return false;
    nextOffset_ = data.offset;
    --outstandingCount_;
    return true;
}

bool ClosedFileSender::onProgressAck(const ClosedFileProgressAckFrame &ack) {
    if (!started_ || handle_ == 0 || ack.handle != handle_ ||
        ack.contiguousOffset > begin_.size || ack.contiguousOffset > nextOffset_ ||
        ack.contiguousOffset < ackedOffset_) return false;

    const uint8_t newWindow = ack.credits <= CLOSED_FILE_SENDER_WINDOW_MAX
        ? ack.credits : CLOSED_FILE_SENDER_WINDOW_MAX;
    const bool changed = ack.contiguousOffset > ackedOffset_ || newWindow != creditWindow_;
    if (!changed) return false;

    // ACKs are cumulative. Retire every transmitted frame covered by this
    // durable high-water mark, but never rewind nextOffset_: a delayed ACK for
    // the first frame in a burst must not make the whole burst repeat.
    while (outstandingCount_ != 0 &&
           outstandingEnds_[outstandingHead_] <= ack.contiguousOffset) {
        outstandingHead_ = static_cast<uint8_t>((outstandingHead_ + 1) %
                                                 CLOSED_FILE_SENDER_WINDOW_MAX);
        --outstandingCount_;
    }
    ackedOffset_ = ack.contiguousOffset;
    creditWindow_ = newWindow;
    return true;
}

bool ClosedFileSender::onRestart(const ClosedFileRestartFrame &restart) {
    if (!started_ || handle_ == 0 || restart.handle != handle_ ||
        restart.restartOffset > begin_.size ||
        memcmp(begin_.fileId, restart.fileId, CLOSED_FILE_ID_BYTES) != 0) return false;
    restartNegotiation(restart.restartOffset);
    return true;
}

bool ClosedFileSender::onStoredAck(const ClosedFileStoredAckFrame &ack) {
    if (!started_ || ack.handle != handle_ || ack.durableStatus == 0 ||
        memcmp(begin_.fileId, ack.fileId, CLOSED_FILE_ID_BYTES) != 0) return false;
    stored_ = true;
    return true;
}
bool ClosedFileSender::isStored() const { return stored_; }

void ClosedFileReceiver::reset() { *this = ClosedFileReceiver(); }
ClosedFileBeginAckFrame ClosedFileReceiver::acceptBegin(const ClosedFileBeginFrame &begin, uint16_t handle,
                                                         uint32_t retainedOffset, uint8_t credits,
                                                         uint8_t status) {
    memcpy(fileId_, begin.fileId, sizeof(fileId_));
    handle_ = handle;
    retainedOffset_ = retainedOffset <= begin.size ? retainedOffset : 0;
    totalSize_ = begin.size;
    active_ = true;
    ClosedFileBeginAckFrame ack = {};
    memcpy(ack.fileId, fileId_, sizeof(fileId_));
    ack.handle = handle_;
    ack.retainedOffset = retainedOffset_;
    ack.status = status;
    ack.credits = credits;
    return ack;
}

ClosedFileTransferResult ClosedFileReceiver::acceptData(const ClosedFileDataFrame &data) {
    if (!active_ || data.handle != handle_ || !data.data || data.length == 0 ||
        data.length > CLOSED_FILE_DATA_BYTES || data.offset + data.length > totalSize_) return ClosedFileTransferResult::invalid;
    if (data.offset < retainedOffset_) return ClosedFileTransferResult::duplicate;
    if (data.offset > retainedOffset_) return ClosedFileTransferResult::future_gap;
    return ClosedFileTransferResult::accepted;
}

bool ClosedFileReceiver::commitData(const ClosedFileDataFrame &data) {
    if (acceptData(data) != ClosedFileTransferResult::accepted) return false;
    retainedOffset_ += data.length;
    return true;
}

ClosedFileProgressAckFrame ClosedFileReceiver::progressAck(uint8_t credits, uint8_t status) const {
    ClosedFileProgressAckFrame ack = {};
    ack.handle = handle_;
    ack.contiguousOffset = retainedOffset_;
    ack.status = status;
    ack.credits = credits;
    return ack;
}

bool ClosedFileReceiver::acceptsComplete(const ClosedFileCompleteFrame &complete) const {
    return active_ && complete.handle == handle_ && complete.size == totalSize_ &&
           complete.size == retainedOffset_ && memcmp(complete.fileId, fileId_, sizeof(fileId_)) == 0;
}
uint32_t ClosedFileReceiver::retainedOffset() const { return retainedOffset_; }
uint16_t ClosedFileReceiver::handle() const { return handle_; }

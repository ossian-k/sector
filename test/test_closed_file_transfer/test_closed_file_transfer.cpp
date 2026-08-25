#include <unity.h>

#include "closed_file_transfer.cpp"

void setUp() {}
void tearDown() {}

static ClosedFileBeginFrame makeBegin(uint32_t size = 480) {
    ClosedFileBeginFrame begin = {};
    for (int i = 0; i < CLOSED_FILE_ID_BYTES; ++i) begin.fileId[i] = (uint8_t)(i + 1);
    begin.size = size;
    return begin;
}

void test_closed_file_resume_uses_retained_offset_and_credits() {
    ClosedFileSender sender;
    ClosedFileReceiver receiver;
    ClosedFileBeginFrame begin = makeBegin();
    sender.start(begin);
    ClosedFileBeginAckFrame ack = receiver.acceptBegin(begin, 42, 240, 4);
    TEST_ASSERT_TRUE(sender.onBeginAck(ack));
    TEST_ASSERT_EQUAL_UINT32(240, sender.nextOffset());
    TEST_ASSERT_EQUAL_UINT8(4, sender.credits());
}

void test_closed_file_receiver_accepts_sequential_duplicates_and_rejects_gaps() {
    ClosedFileReceiver receiver;
    ClosedFileBeginFrame begin = makeBegin();
    receiver.acceptBegin(begin, 42, 0, 4);
    uint8_t bytes[CLOSED_FILE_DATA_BYTES] = {};
    ClosedFileDataFrame data = {42, 0, 240, 0, bytes};
    TEST_ASSERT_EQUAL((int)ClosedFileTransferResult::accepted, (int)receiver.acceptData(data));
    // Classification cannot move the durable cursor. Only the gateway's
    // post-flush commit may make these bytes ACKable.
    TEST_ASSERT_EQUAL_UINT32(0, receiver.retainedOffset());
    TEST_ASSERT_TRUE(receiver.commitData(data));
    TEST_ASSERT_EQUAL((int)ClosedFileTransferResult::duplicate, (int)receiver.acceptData(data));
    data.offset = 241;
    data.length = 1;
    TEST_ASSERT_EQUAL((int)ClosedFileTransferResult::future_gap, (int)receiver.acceptData(data));
    TEST_ASSERT_EQUAL_UINT32(240, receiver.retainedOffset());
}

void test_closed_file_sender_progress_is_monotonic_across_a_burst() {
    ClosedFileSender sender;
    ClosedFileBeginFrame begin = makeBegin(960);
    sender.start(begin);
    ClosedFileBeginAckFrame beginAck = {};
    memcpy(beginAck.fileId, begin.fileId, 16); beginAck.handle = 7; beginAck.credits = 4;
    TEST_ASSERT_TRUE(sender.onBeginAck(beginAck));
    uint8_t bytes[240] = {};
    ClosedFileDataFrame data;
    for (int i = 0; i < 4; ++i) TEST_ASSERT_TRUE(sender.makeData(bytes, sizeof(bytes), 0, data));
    TEST_ASSERT_EQUAL_UINT32(960, sender.nextOffset());
    ClosedFileProgressAckFrame progress = {7, 240, 0, 9};
    TEST_ASSERT_TRUE(sender.onProgressAck(progress));
    TEST_ASSERT_EQUAL_UINT32(960, sender.nextOffset());
    TEST_ASSERT_EQUAL_UINT32(240, sender.ackedOffset());
    progress.contiguousOffset = 960;
    TEST_ASSERT_TRUE(sender.onProgressAck(progress));
    TEST_ASSERT_EQUAL_UINT32(960, sender.ackedOffset());
    TEST_ASSERT_EQUAL_UINT8(9, sender.credits());
    // A delayed ACK from the start of the burst is ignored, including its
    // smaller window; it can never rewind or inflate sender state.
    progress.contiguousOffset = 240;
    progress.credits = 24;
    TEST_ASSERT_FALSE(sender.onProgressAck(progress));
    TEST_ASSERT_EQUAL_UINT32(960, sender.nextOffset());
    TEST_ASSERT_EQUAL_UINT8(9, sender.credits());
}

void test_closed_file_sender_restart_preserves_identity_and_renegotiates() {
    ClosedFileSender sender;
    ClosedFileBeginFrame begin = makeBegin(960);
    sender.start(begin);
    ClosedFileBeginAckFrame beginAck = {};
    memcpy(beginAck.fileId, begin.fileId, 16); beginAck.handle = 7; beginAck.credits = 4;
    TEST_ASSERT_TRUE(sender.onBeginAck(beginAck));
    ClosedFileRestartFrame restart = {};
    memcpy(restart.fileId, begin.fileId, 16); restart.handle = 7; restart.restartOffset = 240;
    TEST_ASSERT_TRUE(sender.onRestart(restart));
    TEST_ASSERT_EQUAL_UINT16(0, sender.handle());
    TEST_ASSERT_EQUAL_UINT32(240, sender.nextOffset());
    beginAck.handle = 8; beginAck.retainedOffset = 480;
    TEST_ASSERT_TRUE(sender.onBeginAck(beginAck));
    TEST_ASSERT_EQUAL_UINT32(480, sender.nextOffset());
    ClosedFileStoredAckFrame stored = {};
    memcpy(stored.fileId, begin.fileId, 16); stored.handle = 8; stored.durableStatus = 1;
    TEST_ASSERT_TRUE(sender.onStoredAck(stored));
    TEST_ASSERT_TRUE(sender.isStored());
}

void test_closed_file_sender_can_cancel_a_radio_queue_failure() {
    ClosedFileSender sender;
    ClosedFileBeginFrame begin = makeBegin();
    sender.start(begin);
    ClosedFileBeginAckFrame beginAck = {};
    memcpy(beginAck.fileId, begin.fileId, 16); beginAck.handle = 7; beginAck.credits = 4;
    TEST_ASSERT_TRUE(sender.onBeginAck(beginAck));
    uint8_t bytes[240] = {};
    ClosedFileDataFrame data;
    TEST_ASSERT_TRUE(sender.makeData(bytes, sizeof(bytes), 0, data));
    TEST_ASSERT_EQUAL_UINT32(240, sender.nextOffset());
    TEST_ASSERT_TRUE(sender.cancelData(data));
    TEST_ASSERT_EQUAL_UINT32(0, sender.nextOffset());
    TEST_ASSERT_EQUAL_UINT8(4, sender.credits());
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_closed_file_resume_uses_retained_offset_and_credits);
    RUN_TEST(test_closed_file_receiver_accepts_sequential_duplicates_and_rejects_gaps);
    RUN_TEST(test_closed_file_sender_progress_is_monotonic_across_a_burst);
    RUN_TEST(test_closed_file_sender_restart_preserves_identity_and_renegotiates);
    RUN_TEST(test_closed_file_sender_can_cancel_a_radio_queue_failure);
    return UNITY_END();
}

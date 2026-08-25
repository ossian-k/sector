// v3 closed-file wire codec coverage. The v2 record-frame tests were removed
// with the live relay protocol.
#include <Arduino.h>
#include <Preferences.h>
#include <unity.h>
#include <WiFi.h>
unsigned long _mock_millis_val = 0;
WiFiClass WiFi;
#include "config.h"
#include "espnow_link.cpp"

void setUp() { resetLinkState(); }
void tearDown() {}

void test_closed_file_v3_all_frame_boundaries_roundtrip() {
    uint8_t bytes[CLOSED_FILE_DATA_MAX_BYTES] = {}, id[CLOSED_FILE_ID_BYTES];
    for (uint8_t i=0;i<sizeof(id);++i) id[i]=i;
    ClosedFileBeginFrame begin={}; memcpy(begin.fileId,id,sizeof(id)); begin.size=0x10203040; begin.crc32=0xa1b2c3d4; begin.bootId=9; begin.firstSeq=10; begin.lastSeq=20; begin.firstTsMs=-1234567890123LL; begin.lastTsMs=1234567890123LL; begin.recordCount=11;
    TEST_ASSERT_EQUAL(CLOSED_FILE_BEGIN_BYTES,encodeClosedFileBegin(bytes,sizeof(bytes),begin));
    ClosedFileBeginFrame decodedBegin; TEST_ASSERT_TRUE(decodeClosedFileBegin(bytes,CLOSED_FILE_BEGIN_BYTES,decodedBegin)); TEST_ASSERT_EQUAL_UINT32(begin.crc32,decodedBegin.crc32);
    ClosedFileBeginAckFrame beginAck={}; memcpy(beginAck.fileId,id,sizeof(id)); beginAck.handle=0x1234; beginAck.retainedOffset=240; beginAck.status=2; beginAck.credits=24;
    TEST_ASSERT_EQUAL(CLOSED_FILE_BEGIN_ACK_BYTES,encodeClosedFileBeginAck(bytes,sizeof(bytes),beginAck)); ClosedFileBeginAckFrame decodedBeginAck; TEST_ASSERT_TRUE(decodeClosedFileBeginAck(bytes,CLOSED_FILE_BEGIN_ACK_BYTES,decodedBeginAck)); TEST_ASSERT_EQUAL_UINT16(beginAck.handle,decodedBeginAck.handle);
    uint8_t payload[CLOSED_FILE_DATA_BYTES]; for(size_t i=0;i<sizeof(payload);++i) payload[i]=(uint8_t)i;
    ClosedFileDataFrame data={}; data.handle=7; data.offset=240; data.length=sizeof(payload); data.flags=3; data.data=payload;
    TEST_ASSERT_EQUAL(CLOSED_FILE_DATA_MAX_BYTES,encodeClosedFileData(bytes,sizeof(bytes),data)); ClosedFileDataFrame decodedData; TEST_ASSERT_TRUE(decodeClosedFileData(bytes,sizeof(bytes),decodedData)); TEST_ASSERT_EQUAL_UINT8_ARRAY(payload,decodedData.data,sizeof(payload));
    ClosedFileProgressAckFrame progress={}; progress.handle=7; progress.contiguousOffset=480; progress.status=1; progress.credits=23;
    TEST_ASSERT_EQUAL(CLOSED_FILE_PROGRESS_ACK_BYTES,encodeClosedFileProgressAck(bytes,sizeof(bytes),progress)); ClosedFileProgressAckFrame decodedProgress; TEST_ASSERT_TRUE(decodeClosedFileProgressAck(bytes,CLOSED_FILE_PROGRESS_ACK_BYTES,decodedProgress)); TEST_ASSERT_EQUAL_UINT32(480,decodedProgress.contiguousOffset);
    ClosedFileCompleteFrame complete={}; memcpy(complete.fileId,id,sizeof(id)); complete.handle=7; complete.size=480; complete.sourceCrc32=begin.crc32;
    TEST_ASSERT_EQUAL(CLOSED_FILE_COMPLETE_BYTES,encodeClosedFileComplete(bytes,sizeof(bytes),complete)); ClosedFileCompleteFrame decodedComplete; TEST_ASSERT_TRUE(decodeClosedFileComplete(bytes,CLOSED_FILE_COMPLETE_BYTES,decodedComplete)); TEST_ASSERT_EQUAL_UINT32(complete.sourceCrc32,decodedComplete.sourceCrc32);
    ClosedFileStoredAckFrame stored={}; memcpy(stored.fileId,id,sizeof(id)); stored.handle=7; stored.durableStatus=1;
    TEST_ASSERT_EQUAL(CLOSED_FILE_STORED_ACK_BYTES,encodeClosedFileStoredAck(bytes,sizeof(bytes),stored)); ClosedFileStoredAckFrame decodedStored; TEST_ASSERT_TRUE(decodeClosedFileStoredAck(bytes,CLOSED_FILE_STORED_ACK_BYTES,decodedStored)); TEST_ASSERT_EQUAL_UINT8(1,decodedStored.durableStatus);
    ClosedFileRestartFrame restart={}; memcpy(restart.fileId,id,sizeof(id)); restart.handle=7; restart.restartOffset=0; restart.reason=2;
    TEST_ASSERT_EQUAL(CLOSED_FILE_RESTART_BYTES,encodeClosedFileRestart(bytes,sizeof(bytes),restart)); ClosedFileRestartFrame decodedRestart; TEST_ASSERT_TRUE(decodeClosedFileRestart(bytes,CLOSED_FILE_RESTART_BYTES,decodedRestart)); TEST_ASSERT_EQUAL_UINT8(2,decodedRestart.reason);
}
void test_closed_file_v3_rejects_bad_header_length_and_payload() {
    uint8_t bytes[CLOSED_FILE_DATA_MAX_BYTES]={}; ClosedFileBeginFrame begin={};
    TEST_ASSERT_EQUAL(CLOSED_FILE_BEGIN_BYTES,encodeClosedFileBegin(bytes,sizeof(bytes),begin)); ClosedFileBeginFrame decoded;
    TEST_ASSERT_FALSE(decodeClosedFileBegin(bytes,CLOSED_FILE_BEGIN_BYTES-1,decoded)); bytes[0]=2; TEST_ASSERT_FALSE(decodeClosedFileBegin(bytes,CLOSED_FILE_BEGIN_BYTES,decoded));
    uint8_t payload[CLOSED_FILE_DATA_BYTES+1]={}; ClosedFileDataFrame data={}; data.data=payload; data.length=CLOSED_FILE_DATA_BYTES+1; TEST_ASSERT_EQUAL(0,encodeClosedFileData(bytes,sizeof(bytes),data));
}
int main(int,char**) { UNITY_BEGIN(); RUN_TEST(test_closed_file_v3_all_frame_boundaries_roundtrip); RUN_TEST(test_closed_file_v3_rejects_bad_header_length_and_payload); return UNITY_END(); }

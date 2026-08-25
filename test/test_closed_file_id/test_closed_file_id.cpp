#include <unity.h>
#include "closed_file_id.cpp"
void setUp() {} void tearDown() {}
void test_sha256_primitive_matches_known_vector() {
    Sha sha; init(sha); const uint8_t data[] = {'a','b','c'}; uint8_t digest[32];
    add(sha, data, sizeof(data)); finish(sha, digest);
    const uint8_t expected[] = {0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected,digest,sizeof(digest));
}
void test_file_id_is_deterministic_domain_separated_and_opaque() {
    const uint8_t key[16] = {1,2,3}; uint8_t a[16], b[16], c[16];
    TEST_ASSERT_TRUE(deriveClosedFileId(key,sizeof(key),"car/log/a-v3.logenc",a));
    TEST_ASSERT_TRUE(deriveClosedFileId(key,sizeof(key),"car/log/a-v3.logenc",b));
    TEST_ASSERT_TRUE(deriveClosedFileId(key,sizeof(key),"car/log/b-v3.logenc",c));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(a,b,sizeof(a)); TEST_ASSERT_NOT_EQUAL(0,memcmp(a,c,sizeof(a)));
    const uint8_t expected[16] = {0xbe,0x42,0xea,0xe7,0x77,0x18,0x59,0xec,0x8b,0xb8,0xdd,0xdb,0x2e,0xc5,0x47,0xfc};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected,a,sizeof(a));
    TEST_ASSERT_FALSE(deriveClosedFileId(key,sizeof(key),"/absolute.logenc",c));
}
int main(int,char**){UNITY_BEGIN();RUN_TEST(test_sha256_primitive_matches_known_vector);RUN_TEST(test_file_id_is_deterministic_domain_separated_and_opaque);return UNITY_END();}

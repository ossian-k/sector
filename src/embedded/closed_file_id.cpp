#include "closed_file_id.h"

#include <string.h>

namespace {
struct Sha { uint32_t s[8]; uint64_t bits; uint8_t buf[64]; size_t n; };
const uint32_t k[64] = {0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U};
inline uint32_t r(uint32_t x,uint8_t n){return(x>>n)|(x<<(32-n));}
void block(Sha &c,const uint8_t *p){uint32_t w[64];for(int i=0;i<16;i++)w[i]=((uint32_t)p[4*i]<<24)|((uint32_t)p[4*i+1]<<16)|((uint32_t)p[4*i+2]<<8)|p[4*i+3];for(int i=16;i<64;i++)w[i]=w[i-16]+(r(w[i-15],7)^r(w[i-15],18)^(w[i-15]>>3))+w[i-7]+(r(w[i-2],17)^r(w[i-2],19)^(w[i-2]>>10));uint32_t a=c.s[0],b=c.s[1],d=c.s[3],e=c.s[4],f=c.s[5],g=c.s[6],h=c.s[7],cc=c.s[2];for(int i=0;i<64;i++){uint32_t t1=h+(r(e,6)^r(e,11)^r(e,25))+((e&f)^((~e)&g))+k[i]+w[i];uint32_t t2=(r(a,2)^r(a,13)^r(a,22))+((a&b)^(a&cc)^(b&cc));h=g;g=f;f=e;e=d+t1;d=cc;cc=b;b=a;a=t1+t2;}c.s[0]+=a;c.s[1]+=b;c.s[2]+=cc;c.s[3]+=d;c.s[4]+=e;c.s[5]+=f;c.s[6]+=g;c.s[7]+=h;}
void init(Sha &c){const uint32_t v[8]={0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U};memcpy(c.s,v,sizeof(v));c.bits=0;c.n=0;}
void add(Sha &c,const uint8_t *p,size_t n){while(n--){c.buf[c.n++]=*p++;if(c.n==64){block(c,c.buf);c.bits+=512;c.n=0;}}}
void finish(Sha &c,uint8_t out[32]){c.bits+=c.n*8;c.buf[c.n++]=0x80;if(c.n>56){while(c.n<64)c.buf[c.n++]=0;block(c,c.buf);c.n=0;}while(c.n<56)c.buf[c.n++]=0;for(int i=7;i>=0;i--)c.buf[c.n++]=(uint8_t)(c.bits>>(8*i));block(c,c.buf);for(int i=0;i<8;i++){out[4*i]=(uint8_t)(c.s[i]>>24);out[4*i+1]=(uint8_t)(c.s[i]>>16);out[4*i+2]=(uint8_t)(c.s[i]>>8);out[4*i+3]=(uint8_t)c.s[i];}}
void hmac(const uint8_t *key,size_t keyLen,const uint8_t *data,size_t n,uint8_t out[32]){uint8_t kb[64]={},inner[32];if(keyLen>64){Sha c;init(c);add(c,key,keyLen);finish(c,kb);}else memcpy(kb,key,keyLen);for(int i=0;i<64;i++)kb[i]^=0x36;Sha c;init(c);add(c,kb,64);add(c,data,n);finish(c,inner);for(int i=0;i<64;i++)kb[i]^=0x36^0x5c;init(c);add(c,kb,64);add(c,inner,32);finish(c,out);}
}

bool deriveClosedFileId(const uint8_t *key, size_t keyLen, const char *path, uint8_t out[CLOSED_FILE_ID_BYTES]) {
    if (!key || keyLen == 0 || !path || !out || path[0] == '/') return false;
    static const char domain[] = "sector-file-id-v3";
    uint8_t message[256];
    const size_t pathLen = strlen(path);
    if (sizeof(domain) + pathLen > sizeof(message)) return false;
    memcpy(message, domain, sizeof(domain)); // includes NUL separator
    memcpy(message + sizeof(domain), path, pathLen);
    uint8_t digest[32];
    hmac(key, keyLen, message, sizeof(domain) + pathLen, digest);
    memcpy(out, digest, CLOSED_FILE_ID_BYTES);
    return true;
}

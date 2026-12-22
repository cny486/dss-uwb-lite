#pragma once
// Portable C/C++ codec. All multibyte wire fields are little endian.
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <float.h>

enum { V2_QUERY=1, V2_MASTER, V2_SLAVE, V2_RANGE, V2_EXIT };
enum { V2_CAPABLE=1, V2_MASTER_READY, V2_SLAVE_READY, V2_RESULT, V2_EXITED,
       V2_TIMEOUT, V2_BUSY, V2_NOT_READY, V2_RADIO_ERROR, V2_INVALID };
enum { V2_POLL=1, V2_RESP, V2_FINAL, V2_DONE };
typedef struct { uint32_t id, scope; uint16_t peer; uint8_t op,n,f,t; } v2_request;
typedef struct { uint32_t id; uint8_t status; float meters; } v2_reply;
static inline uint32_t v2_get(const uint8_t *p,unsigned n){
    uint32_t x=0; for(unsigned i=0;i<n;i++) x|=(uint32_t)p[i]<<(8*i); return x;
}
static inline void v2_put(uint8_t *p,uint32_t x,unsigned n){
    for(unsigned i=0;i<n;i++) p[i]=(uint8_t)(x>>(8*i));
}
static inline bool v2_addr(unsigned a){return a>0 && a<65535;}
static inline bool v2_count(unsigned n){return n==1||n==3||n==5||n==7;}
// Byte 11 is the channel only for role commands. Old controllers sent zero.
static inline uint8_t v2_role_channel(unsigned n){
    if(!n)return 4;
    return (n<=5||n==7)?(uint8_t)n:0;
}
static inline bool v2_distance(double m){return m>0 && m<=FLT_MAX;}
static inline bool v2_valid(v2_request r){
    if(!r.id||r.id>0xffffff||r.op<V2_QUERY||r.op>V2_EXIT)return false;
    if(r.op==V2_RANGE)return !r.scope&&v2_addr(r.peer)&&v2_count(r.n)&&r.f>=3&&r.f<=5&&r.t>=5&&r.t<=50;
    if(r.peer||r.f||r.t)return false;
    if(r.op==V2_MASTER||r.op==V2_SLAVE)return r.scope&&v2_role_channel(r.n);
    return !r.scope&&!r.n;
}
static inline bool v2_encode(uint8_t *p,v2_request r){
    if(!v2_valid(r))return false;
    memcpy(p,"AT+\0V2C0",8); p[7]=(uint8_t)('0'+r.op); v2_put(p+8,r.id,3); p[11]=r.n;
    v2_put(p+12,r.scope,4);
    if(r.op==V2_RANGE){v2_put(p+12,r.peer,2);p[14]=r.f;p[15]=r.t;}
    memcpy(p+16,"EAT",3); return true;
}
static inline bool v2_decode(const uint8_t *p,size_t len,v2_request *r){
    if(len!=19||memcmp(p,"AT+\0V2C",7)||memcmp(p+16,"EAT",3))return false;
    memset(r,0,sizeof *r); r->op=p[7]-'0'; r->id=v2_get(p+8,3); r->n=p[11];
    if(r->op==V2_RANGE){r->peer=(uint16_t)v2_get(p+12,2);r->f=p[14];r->t=p[15];}
    else r->scope=v2_get(p+12,4);
    return v2_valid(*r);
}
static inline uint64_t v2_payload(uint32_t id,uint8_t status,float m){
    uint32_t bits; memcpy(&bits,&m,4); return id|((uint64_t)status<<24)|((uint64_t)bits<<32);
}
static inline bool v2_response(const uint8_t *p,size_t len,v2_request req,v2_reply *r){
    if(len!=19||memcmp(p,"AT+\0V2RS",8)||memcmp(p+16,"EAT",3)||!v2_valid(req))return false;
    r->id=v2_get(p+8,3);r->status=p[11];uint32_t bits=v2_get(p+12,4);memcpy(&r->meters,&bits,4);
    if(req.id!=r->id || (req.op!=r->status && (r->status<V2_TIMEOUT||r->status>V2_INVALID)))return false;
    return r->status==V2_RESULT?v2_distance(r->meters):bits==0;
}
// Air header + payload + 2 hardware FCS bytes. FINAL timestamps start at 20.
static inline unsigned v2_size(unsigned stage){return stage==V2_FINAL?34:stage==V2_DONE?26:22;}
static inline void v2_header(uint8_t *p,uint16_t src,uint16_t dst,uint32_t scope,uint32_t id,uint8_t attempt,uint8_t stage){
    memcpy(p,"\x41\x88\0\xca\xde",5); p[2]=attempt;v2_put(p+5,dst,2);v2_put(p+7,src,2);
    memcpy(p+9,"UV2",3);p[12]=stage;v2_put(p+13,scope,4);v2_put(p+17,id,3);
}
static inline bool v2_match(const uint8_t *p,unsigned len,uint16_t self,uint16_t peer,uint32_t scope,uint32_t id,uint8_t attempt,uint8_t stage){
    uint8_t expected[20];
    if(stage<V2_POLL||stage>V2_DONE||len!=v2_size(stage)||!v2_addr(self)||!v2_addr(peer)||self==peer||!scope||!id||id>0xffffff||!attempt||attempt>35)return false;
    v2_header(expected,peer,self,scope,id,attempt,stage);return !memcmp(p,expected,20);
}
static inline float v2_meters(const uint8_t *p,uint32_t poll_rx,uint32_t resp_tx,uint32_t final_rx){
    uint32_t a=v2_get(p+20,4),b=v2_get(p+24,4),c=v2_get(p+28,4);
    double ra=b-a,rb=final_rx-resp_tx,da=c-b,db=resp_tx-poll_rx;
    if(!ra||!rb||!da||!db||ra>640000000||rb>640000000||da>640000000||db>640000000)return 0;
    return (float)((ra*rb-da*db)/(ra+rb+da+db)*299702547.0/63897600000.0);
}
static inline float v2_aggregate(float *a,unsigned n){
    if(!v2_count(n))return 0;
    for(unsigned i=0;i<n;i++){
        if(!v2_distance(a[i]))return 0;
        for(unsigned j=i;j&&a[j]<a[j-1];j--){float t=a[j];a[j]=a[j-1];a[j-1]=t;}
    }
    if(n==1)return a[0];
    double sum=0;for(unsigned i=1;i+1<n;i++)sum+=a[i];return (float)(sum/(n-2));
}
typedef struct {uint16_t last; unsigned changes; int64_t last_hard_us;} v2_health;
enum {V2_KEEP, V2_SOFT, V2_HARD};
static inline unsigned v2_recovery(v2_health *h,uint16_t peer,bool ok,bool fault,int64_t now){
    if(ok){h->last=0;h->changes=0;return V2_KEEP;}
    if(h->last!=peer){h->last=peer;h->changes++;}
    if((fault||h->changes>=4)&&(!h->last_hard_us||now-h->last_hard_us>=5000000)){
        h->last_hard_us=now;h->changes=0;return V2_HARD;
    }
    return h->changes>=2||fault?V2_SOFT:V2_KEEP;
}

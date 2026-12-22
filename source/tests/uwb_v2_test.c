#include "../common/uwb_v2.h"
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

int main(void)
{
    uint8_t p[34] = {0};
    const uint8_t wire[19] = {'A','T','+',0,'V','2','C','4',3,2,1,3,0x34,0x12,4,20,'E','A','T'};
    v2_request q = {0x010203,0,0x1234,V2_RANGE,3,4,20}, d;
    v2_reply r;
    CHECK(v2_encode(p,q) && !memcmp(p,wire,19));
    CHECK(v2_decode(p,19,&d) && d.id==q.id && d.peer==q.peer && d.n==3 && d.f==4 && d.t==20);
    CHECK(!v2_decode(p,18,&d) && !v2_decode(p,20,&d));
    p[11]=2; CHECK(!v2_decode(p,19,&d));
    p[11]=3; p[18]=0; CHECK(!v2_decode(p,19,&d));
    v2_request calibration=q;
    calibration.n=5;
    CHECK(v2_encode(p,calibration) && p[11]==5 && v2_decode(p,19,&d) && d.n==5);
    float round_samples[]={10,12,11,90,16};
    CHECK(v2_aggregate(round_samples,d.n)==13);
    v2_request role = {7,0x89abcdef,0,V2_SLAVE,0,0,0};
    CHECK(v2_encode(p,role) && v2_decode(p,19,&d) && d.scope==role.scope);
    for(unsigned op=V2_MASTER;op<=V2_SLAVE;op++) {
        role.op=(uint8_t)op;
        for(unsigned ch=0;ch<256;ch++) {
            role.n=(uint8_t)ch;
            const bool valid=ch<=5||ch==7;
            CHECK(v2_role_channel(ch)==(valid?(ch?ch:4):0));
            CHECK(v2_encode(p,role)==valid);
            if(valid)CHECK(p[11]==ch);
            p[11]=(uint8_t)ch;
            CHECK(v2_decode(p,19,&d)==valid);
            if(valid)CHECK(d.n==ch && d.scope==role.scope && d.op==op);
        }
    }
    role.n=4;
    role.scope=0; CHECK(!v2_encode(p,role));
    role.op=V2_QUERY; CHECK(!v2_encode(p,role));
    role.op=V2_EXIT; CHECK(!v2_encode(p,role));
    role.n=0; CHECK(v2_encode(p,role) && v2_decode(p,19,&d) && d.op==V2_EXIT);
    memcpy(p,"AT+\0V2RS",8);
    uint64_t payload=v2_payload(q.id,V2_RESULT,1.5f);
    for(unsigned i=0;i<8;i++) p[8+i]=(uint8_t)(payload>>(8*i));
    CHECK(v2_response(p,19,q,&r) && r.meters==1.5f);
    p[8]^=1; CHECK(!v2_response(p,19,q,&r)); p[8]^=1;
    v2_put(p+12,0x7fc00000,4); CHECK(!v2_response(p,19,q,&r));
    p[11]=V2_BUSY; CHECK(!v2_response(p,19,q,&r));
    v2_put(p+12,0,4); CHECK(v2_response(p,19,q,&r));
    p[11]=V2_MASTER_READY; CHECK(!v2_response(p,19,q,&r));

    for(unsigned s=V2_POLL;s<=V2_DONE;s++) {
        unsigned len=v2_size(s);
        v2_header(p,1,2,3,4,5,s);
        CHECK(v2_match(p,len,2,1,3,4,5,s));
        CHECK(!v2_match(p,len-1,2,1,3,4,5,s));
        CHECK(!v2_match(p,len,1,2,3,4,5,s));
        for(unsigned i=0;i<20;i++) {
            p[i]^=1; CHECK(!v2_match(p,len,2,1,3,4,5,s)); p[i]^=1;
        }
    }
    /* Both clocks wrap; reply delays 1000 and 2000 ticks, ToF 100 ticks. */
    v2_put(p+20,0xffffff00u,4); v2_put(p+24,944,4); v2_put(p+28,2944,4);
    float m=v2_meters(p,0xffffff00u,744,2944);
    CHECK(m>0.469f && m<0.470f);
    CHECK(!v2_meters(p,744,744,2944));
    CHECK(!v2_meters(p,745,744,2944));
    float a[]={4,1,2,100,3,7,6};
    CHECK(v2_aggregate(a,1)==4 && !v2_aggregate(a,2));
    CHECK(v2_aggregate(a,3)==2 && v2_aggregate(a,5)==3);
    CHECK(v2_aggregate(a,7)>4.39f && v2_aggregate(a,7)<4.41f);
    a[3]=0; CHECK(!v2_aggregate(a,7));

    v2_health h={0};
    for(int i=1;i<=100;i++) CHECK(v2_recovery(&h,1,false,false,i)==V2_KEEP);
    CHECK(v2_recovery(&h,2,false,false,101)==V2_SOFT);
    CHECK(v2_recovery(&h,3,false,false,102)==V2_SOFT);
    CHECK(v2_recovery(&h,4,false,false,103)==V2_HARD);
    CHECK(v2_recovery(&h,4,false,true,5000102)==V2_SOFT);
    CHECK(v2_recovery(&h,4,false,true,5000103)==V2_HARD);
    CHECK(v2_recovery(&h,4,true,false,5000104)==V2_KEEP && !h.last && !h.changes);
    return 0;
}

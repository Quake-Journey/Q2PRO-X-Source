#include "../src/client/q2servers_cache.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    q2sc_address_t out[Q2SC_MAX]; int n;
    const unsigned char good[]={37,120,205,29,0x6d,0x0f,37,120,205,29,0x6d,0x0f};
    assert(Q2SC_Binary(good,sizeof(good),out,&n) && n==1 && out[0].port==27919);
    assert(!Q2SC_Binary(good,0,out,&n));
    assert(!Q2SC_Binary(good,7,out,&n));
    const unsigned char zero[]={0,0,0,0,0,0};
    assert(!Q2SC_Binary(zero,sizeof(zero),out,&n));
    const char *json="{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1793372390,\"servers\":[\"37.120.205.29:27919\"]}";
    assert(Q2SC_JSON(json,strlen(json),out,&n) && n==1 && out[0].port==27919);
    assert(!Q2SC_JSON(json,strlen(json)-1,out,&n));
    const char *bad[]={"", "[]", "<html>outage</html>",
        "{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[]}",
        "{\"version\":2,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[\"1.2.3.4:27910\"]}",
        "{\"version\":1,\"source\":\"other\",\"saved\":1,\"servers\":[\"1.2.3.4:27910\"]}",
        "{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[\"1.2.3.4:0\"]}",
        "{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[\"256.2.3.4:27910\"]}",
        "{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[\"1.2.3.4:27910\"]}{}"};
    for(unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++) assert(!Q2SC_JSON(bad[i],strlen(bad[i]),out,&n));
    puts("q2servers codec: valid binary/JSON, dedup, empty/truncated/malformed/invalid source/version/address: PASS");
}

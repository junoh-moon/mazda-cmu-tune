/* Socket framing and row boundaries use real stream sockets and the product
 * codec. The interface, kernel filter and stock firewall are exercised in the VM. */
#include "../../daemon/netdiag.c"
#include <assert.h>

static char last_row[4096];
int netdiag_write(const char *line)
{
    assert(strlen(line) < sizeof last_row);
    strcpy(last_row, line);
    return 1;
}

int main(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair));
    worker.read = pair[0];
    worker.write = pair[1];
    struct sample s = {0};
    unsigned char msg[300] = {0x12,0x34,1,0,0,1,0,0,0,0,0,1,
                              3,'M','A','P',5,'N','A','V','E','R',3,'C','O','M',0,0,1,0,1,
                              0,0,41,4,208,0,0,0,0,0,0};
    unsigned char response[DNS_REPLY_MAX];
    size_t n = refusal(&s, msg, 42, response);
    assert(n == 31 && response[0] == 0x12 && response[1] == 0x34);
    assert(response[2] == 0x81 && response[3] == 5 && response[5] == 1 && !response[11]);
    assert(!memcmp(response + 12, msg + 12, n - 12));
    assert(refusal(&s, msg, 42, response) == n && s.queries == 2 && s.used == 1);
    emit(&s, 61000, 0);
    netdiag_drain();
    assert(strstr(last_row, " dns n=2 names=map.naver.com ") && !s.queries);
    last_row[0] = 0;
    emit(&s, 121000, 0);
    netdiag_drain();
    assert(!*last_row);
    for (unsigned i = 0; i < 10; ++i) {
        msg[13] = 'a' + i;
        assert(refusal(&s, msg, 42, response) == n);
    }
    assert(s.used == 8);
    uint8_t late[] = {0,1,1,0,0,1,0,0,0,0,0,0,3,'o','n','e',3,'a','p','p',0,0,1,0,1};
    assert(refusal(&s, late, sizeof late, response) == sizeof late);
    /* Naver lookups stay countable after eight distinct names filled the row. */
    msg[13] = 'z';
    assert(refusal(&s, msg, 42, response) == n);
    /* Disallowed log characters still get a valid refusal. */
    msg[13] = '\n';
    assert(refusal(&s, msg, 42, response) == n);
    emit(&s, 181000, 0);
    netdiag_drain();
    assert(strstr(last_row, "dns n=13 names=") && strchr(last_row, '\n') == last_row + strlen(last_row)-1);
    assert(strstr(last_row, " naver=11 "));
    /* A truncated or compressed first question must never create a false name. */
    msg[12] = 0xc0;
    msg[13] = 12;
    assert(refusal(&s, msg, 14, response) == 12 && response[3] == 5 && !response[5]);
    assert(!refusal(&s, msg, 8, response));
    msg[2] |= 0x80;
    assert(!refusal(&s, msg, 42, response)); /* responses are never answered */
    close(pair[0]);
    close(pair[1]);
    puts("PASS DNS refusal, bounded session names and minute counters");
    return 0;
}

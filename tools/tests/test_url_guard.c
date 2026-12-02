/* Host unit tests for main/url_guard.c. Run by tools/run_host_tests.py. */
#include <stdio.h>
#include <string.h>

#include "url_guard.h"

static int checks, fails;

static void expect(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

int main(void)
{
    char err[64] = "";

    /* Blocked schemes and malformed URLs */
    expect(!url_guard_allow(NULL, err, sizeof(err)), "NULL url blocked");
    expect(!url_guard_allow("", err, sizeof(err)), "empty url blocked");
    expect(!url_guard_allow("file:///etc/passwd", err, sizeof(err)), "file:// blocked");
    expect(!url_guard_allow("ftp://1.1.1.1/a", err, sizeof(err)), "ftp:// blocked");
    expect(!url_guard_allow("http://", err, sizeof(err)), "empty host blocked");
    expect(!url_guard_allow("https://[::1", err, sizeof(err)), "unclosed bracket blocked");

    /* Blocked hostnames and IPv4 private/loopback/reserved ranges */
    expect(!url_guard_allow("http://localhost/x", err, sizeof(err)), "localhost blocked");
    expect(!url_guard_allow("http://LOCALHOST./x", err, sizeof(err)), "LOCALHOST. blocked");
    expect(!url_guard_allow("http://0.0.0.0/x", err, sizeof(err)), "0.0.0.0 blocked");
    expect(!url_guard_allow("http://0.1.2.3/x", err, sizeof(err)), "0/8 blocked");
    expect(!url_guard_allow("http://127.0.0.1/x", err, sizeof(err)), "127.0.0.1 blocked");
    expect(!url_guard_allow("http://user:pass@127.0.0.1:8080/x", err, sizeof(err)), "userinfo@127.0.0.1 blocked");
    expect(!url_guard_allow("http://10.0.0.1/x", err, sizeof(err)), "10/8 blocked");
    expect(!url_guard_allow("http://100.64.0.1/x", err, sizeof(err)), "100.64/10 CGNAT blocked");
    expect(!url_guard_allow("http://100.127.255.254/x", err, sizeof(err)), "100.127/10 CGNAT blocked");
    expect(!url_guard_allow("http://172.16.0.1/x", err, sizeof(err)), "172.16/12 blocked");
    expect(!url_guard_allow("http://172.31.255.1/x", err, sizeof(err)), "172.31/12 blocked");
    expect(!url_guard_allow("http://192.168.1.1/x", err, sizeof(err)), "192.168/16 blocked");
    expect(!url_guard_allow("http://169.254.169.254/latest", err, sizeof(err)), "169.254/16 link-local blocked");
    expect(!url_guard_allow("http://224.0.0.1/x", err, sizeof(err)), "224/4 multicast blocked");
    expect(!url_guard_allow("http://255.255.255.255/x", err, sizeof(err)), "255.255.255.255 blocked");

    /* Public IPv4 allowed */
    expect(url_guard_allow("https://1.1.1.1/img.png", err, sizeof(err)), "1.1.1.1 allowed");
    expect(url_guard_allow("http://8.8.8.8:8080/img.jpg", err, sizeof(err)), "8.8.8.8 allowed");
    expect(url_guard_allow("http://172.32.0.1/img.jpg", err, sizeof(err)), "172.32.0.1 public allowed");
    expect(url_guard_allow("http://100.128.0.1/img.jpg", err, sizeof(err)), "100.128.0.1 public allowed");

    /* Blocked IPv6 special ranges (incl. ::, ff00::/8, fec0::/10, NAT64, v4-mapped) */
    expect(!url_guard_allow("http://[::]/x", err, sizeof(err)), ":: unspecified blocked");
    expect(!url_guard_allow("http://[::1]/x", err, sizeof(err)), "::1 loopback blocked");
    expect(!url_guard_allow("http://[fc00::1]/x", err, sizeof(err)), "fc00::/7 blocked");
    expect(!url_guard_allow("http://[fd12:3456::1]/x", err, sizeof(err)), "fd00::/8 blocked");
    expect(!url_guard_allow("http://[fe80::1]/x", err, sizeof(err)), "fe80::/10 link-local blocked");
    expect(!url_guard_allow("http://[fec0::1]/x", err, sizeof(err)), "fec0::/10 site-local blocked");
    expect(!url_guard_allow("http://[ff02::1]/x", err, sizeof(err)), "ff00::/8 multicast blocked");
    expect(!url_guard_allow("http://[::ffff:127.0.0.1]/x", err, sizeof(err)), "::ffff:127.0.0.1 blocked");
    expect(!url_guard_allow("http://[::ffff:192.168.1.10]/x", err, sizeof(err)), "::ffff:192.168.1.10 blocked");
    expect(!url_guard_allow("http://[64:ff9b::10.0.0.1]/x", err, sizeof(err)), "NAT64 64:ff9b::10.0.0.1 blocked");
    expect(!url_guard_allow("http://[::127.0.0.1]/x", err, sizeof(err)), "IPv4-compat ::127.0.0.1 blocked");

    /* Public IPv6 allowed */
    expect(url_guard_allow("https://[2606:4700:4700::1111]/img.png", err, sizeof(err)), "public IPv6 allowed");
    expect(url_guard_allow("https://[::ffff:1.1.1.1]/img.png", err, sizeof(err)), "::ffff:1.1.1.1 allowed");
    expect(url_guard_allow("https://[64:ff9b::1.1.1.1]/img.png", err, sizeof(err)), "NAT64 public allowed");

    /* Intranet mode: allow RFC1918 / CGNAT / ULA, keep loopback/link-local/multicast blocked */
    expect(url_guard_allow_lan("http://192.168.31.25:9375/api/share/x/snapshot?format=ek410-frame", err, sizeof(err)),
           "lan: 192.168 allowed");
    expect(url_guard_allow_lan("http://10.0.0.1/img.jpg", err, sizeof(err)), "lan: 10/8 allowed");
    expect(url_guard_allow_lan("http://172.16.5.10/a.bin", err, sizeof(err)), "lan: 172.16/12 allowed");
    expect(url_guard_allow_lan("http://100.64.0.1/a.png", err, sizeof(err)), "lan: 100.64/10 CGNAT allowed");
    expect(url_guard_allow_lan("http://[fd12:3456::1]/a.png", err, sizeof(err)), "lan: IPv6 ULA allowed");
    expect(url_guard_allow_lan("http://[::ffff:192.168.31.25]/a", err, sizeof(err)), "lan: v4-mapped 192.168 allowed");
    expect(url_guard_allow_lan("https://1.1.1.1/a.png", err, sizeof(err)), "lan: public allowed");

    expect(!url_guard_allow_lan("http://localhost/x", err, sizeof(err)), "lan: localhost blocked");
    expect(!url_guard_allow_lan("http://127.0.0.1/x", err, sizeof(err)), "lan: 127.0.0.1 blocked");
    expect(!url_guard_allow_lan("http://0.0.0.0/x", err, sizeof(err)), "lan: 0.0.0.0 blocked");
    expect(!url_guard_allow_lan("http://169.254.169.254/latest", err, sizeof(err)), "lan: link-local blocked");
    expect(!url_guard_allow_lan("http://224.0.0.1/x", err, sizeof(err)), "lan: multicast blocked");
    expect(!url_guard_allow_lan("http://[::1]/x", err, sizeof(err)), "lan: ::1 blocked");
    expect(!url_guard_allow_lan("http://[fe80::1]/x", err, sizeof(err)), "lan: fe80::/10 blocked");
    expect(!url_guard_allow_lan("file:///etc/passwd", err, sizeof(err)), "lan: file:// blocked");

    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}

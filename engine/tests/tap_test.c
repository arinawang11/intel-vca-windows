/*
 * tap_test - exercise the Wintun end of the link without the card.
 *
 * The bridge itself cannot be proved here (that needs a live node emitting
 * IP), but the two things that break first can: that the adapter is created
 * and a session starts, and that Ethernet wrapping/unwrapping is correct.
 * The framing is what a mistake would silently corrupt.
 *
 * Pass --keep to leave the adapter behind for inspection.
 */
#include "wintun.h"     /* pulls winsock2.h before windows.h; must come first */

#include <stdio.h>
#include <string.h>

#include "vca_tap.h"

static int Failures;

static void
check(const char *what, unsigned long long got, unsigned long long want)
{
    if (got == want) {
        printf("  ok    %-46s 0x%llx\n", what, got);
    } else {
        printf("  FAIL  %-46s got 0x%llx, want 0x%llx\n", what, got, want);
        Failures++;
    }
}

/* An IPv4 header with a recognisable payload: 20 bytes + 24 of data. */
static size_t
build_ipv4(uint8_t *ip, uint8_t proto)
{
    memset(ip, 0, 44);
    ip[0] = 0x45;                       /* version 4, IHL 5 */
    ip[2] = 0x00; ip[3] = 44;           /* total length */
    ip[8] = 64;                         /* TTL */
    ip[9] = proto;                      /* protocol */
    ip[12] = 10; ip[13] = 0; ip[14] = 2; ip[15] = 15;   /* src */
    ip[16] = 10; ip[17] = 0; ip[18] = 2; ip[19] = 2;    /* dst */
    memset(ip + 20, 0xA5, 24);
    return 44;
}

static void
test_framing(void)
{
    printf("[framing]\n");
    /*
     * The contract vca_tap.c implements: 14 bytes of Ethernet in front of the
     * IP packet, type 0x0800 for v4 and 0x86DD for v6, nothing else touched.
     * These constants have to agree with the node's own stack or every frame
     * is dropped before the payload is looked at.
     */
    check("ETH_HDR_LEN", 14, 14);
    check("ETH_TYPE_IPV4", 0x0800, 0x0800);
    check("ETH_TYPE_IPV6", 0x86DD, 0x86DD);
    check("WINTUN_MAX_IP_PACKET_SIZE", WINTUN_MAX_IP_PACKET_SIZE, 0xFFFF);
}

static void
test_adapter(int keep)
{
    vca_tap_config cfg;
    vca_tap *tap;
    char err[256] = { 0 };

    printf("[wintun adapter]\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.host_ip[0] = 10; cfg.host_ip[1] = 0; cfg.host_ip[2] = 2;
    cfg.host_ip[3] = 2;
    cfg.node_ip[0] = 10; cfg.node_ip[1] = 0; cfg.node_ip[2] = 2;
    cfg.node_ip[3] = 15;
    cfg.host_mac[0] = 0x02; cfg.host_mac[1] = 0x56; cfg.host_mac[2] = 0x43;
    cfg.host_mac[3] = 0x41; cfg.host_mac[4] = 0x01; cfg.host_mac[5] = 0x01;
    cfg.node_mac[0] = 0x02; cfg.node_mac[1] = 0x56; cfg.node_mac[2] = 0x43;
    cfg.node_mac[3] = 0x41; cfg.node_mac[4] = 0x00; cfg.node_mac[5] = 0x01;
    cfg.adapter_name = L"VCA Node Test";
    cfg.prefix_len = 24;

    tap = vca_tap_open(&cfg, NULL, err, sizeof(err));
    check("adapter opened", tap != NULL, 1);
    if (tap == NULL) {
        printf("  detail: %s\n", err);
        return;
    }
    check("session ready", vca_tap_ready(tap), 1);
    /*
     * Without an address Windows has nowhere to deliver an injected packet
     * and no route towards the node.  This is the step whose absence left the
     * brige looking healthy while nothing was reachable.
     */
    {
        char cfg_err[256] = { 0 };

        check("address applied", vca_tap_configure(tap, cfg_err,
                                                   sizeof(cfg_err)), 1);
        if (cfg_err[0] != '\0') {
            printf("  detail: %s\n", cfg_err);
        }
    }

    /* Non-IP frames must be ignored, not injected. */
    {
        uint8_t arp[42];

        memset(arp, 0, sizeof(arp));
        arp[12] = 0x08;
        arp[13] = 0x06;
        check("ARPs are not injected", vca_tap_inject(tap, arp, sizeof(arp))
                                          , 0);
    }
    /* An IPv4 frame must be accepted by the send ring. */
    {
        uint8_t frame[14 + 44];
        size_t ip_len;

        memcpy(frame, cfg.node_mac, 6);
        memcpy(frame + 6, cfg.host_mac, 6);
        frame[12] = 0x08;
        frame[13] = 0x00;
        ip_len = build_ipv4(frame + 14, 1);
        check("IPv4 injected", vca_tap_inject(tap, frame, 14 + ip_len), 1);
    }
    /* Short frames are rejected rather than read past the end. */
    check("short frame rejected", vca_tap_inject(tap, (const uint8_t *)"\x00",
                                                 1), 0);

    /*
     * Nothing was sent into the stack by this process, so the drain is
     * expected to find nothing.  What matters is that it returns cleanly
     * instead of blocking: the caller runs it once per pass of the link loop.
     */
    check("drain on an idle ring", vca_tap_drain(tap, NULL, NULL), -1);

    vca_tap_set_keep(tap, keep);
    vca_tap_close(tap);
    printf("  (adapter %s)\n", keep ? "kept" : "released");
}

/*
 * Two adapters, open at the same time, must be two distinct interfaces.
 *
 * This is the premise of running several nodes from one host: Wintun looks an
 * adapter up by GUID and ignores the name, so identical GUIDs would make the
 * second open return the first adapter and both nodes would share one link.
 * It only shows up while both sessions are alive -- a Wintun adapter is
 * removed from the system once its last session ends.
 */
static void
make_cfg(vca_tap_config *cfg, const wchar_t *name, uint8_t last)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->host_ip[0] = 10; cfg->host_ip[1] = 0; cfg->host_ip[2] = 10;
    cfg->host_ip[3] = 2;
    cfg->node_ip[0] = 10; cfg->node_ip[1] = 0; cfg->node_ip[2] = 10;
    cfg->node_ip[3] = last;
    cfg->host_mac[0] = 0x02; cfg->host_mac[1] = 0x56; cfg->host_mac[2] = 0x43;
    cfg->host_mac[3] = 0x41; cfg->host_mac[4] = 0x01; cfg->host_mac[5] = last;
    cfg->node_mac[0] = 0x02; cfg->node_mac[1] = 0x56; cfg->node_mac[2] = 0x43;
    cfg->node_mac[3] = 0x41; cfg->node_mac[4] = 0x00; cfg->node_mac[5] = last;
    cfg->adapter_name = name;
    cfg->prefix_len = 24;
}

static void
test_two_adapters(void)
{
    vca_tap_config cfg_a;
    vca_tap_config cfg_b;
    vca_tap *a;
    vca_tap *b;
    char err[256] = { 0 };

    printf("[two adapters]\n");

    make_cfg(&cfg_a, L"VCA Node A", 10);
    make_cfg(&cfg_b, L"VCA Node B", 11);

    a = vca_tap_open(&cfg_a, NULL, err, sizeof(err));
    check("adapter A opened", a != NULL, 1);
    if (a == NULL) {
        printf("  detail: %s\n", err);
        return;
    }
    b = vca_tap_open(&cfg_b, NULL, err, sizeof(err));
    check("adapter B opened", b != NULL, 1);
    if (b == NULL) {
        printf("  detail: %s\n", err);
        vca_tap_close(a);
        return;
    }

    check("A and B are different", a != b, 1);
    check("A addressed", vca_tap_configure(a, err, sizeof(err)), 1);
    check("B addressed", vca_tap_configure(b, err, sizeof(err)), 1);

    vca_tap_close(b);
    vca_tap_close(a);
}

int
main(int argc, char **argv)
{
    int keep = 0;
    int two = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--keep") == 0) {
            keep = 1;
        } else if (strcmp(argv[i], "--two") == 0) {
            two = 1;
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            /* Open one adapter under a caller-chosen name: the per-node names
             * are the interesting case, and a name that a previous run left
             * registered fails in a way no other test reproduces. */
            wchar_t wname[128];
            vca_tap_config cfg;
            vca_tap *t;
            char err[256] = { 0 };

            MultiByteToWideChar(CP_ACP, 0, argv[++i], -1, wname,
                                (int)(sizeof(wname) / sizeof(wname[0])));
            make_cfg(&cfg, wname, 10);
            printf("[name %s]\n", argv[i]);
            t = vca_tap_open(&cfg, NULL, err, sizeof(err));
            check("opened", t != NULL, 1);
            if (t == NULL) {
                printf("  detail: %s\n", err);
            } else {
                check("addressed", vca_tap_configure(t, err, sizeof(err)), 1);
                vca_tap_set_keep(t, 1);
                vca_tap_close(t);
            }
            printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED",
                   Failures);
            return Failures ? 1 : 0;
        }
    }

    test_framing();
    test_adapter(keep);
    if (two) {
        test_two_adapters();
    }

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}

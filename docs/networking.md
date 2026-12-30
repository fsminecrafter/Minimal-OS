# Networking

## Stack Layers

The kernel network path is:

```text
RTL8139 / RTL8168 -> Ethernet -> IPv4/ARP -> UDP/TCP -> syscall handles
```

`network_manager` selects the NIC driver. Ethernet frames are passed to IPv4,
which dispatches UDP and TCP payloads. ARP resolves next-hop IPv4 addresses to
MAC addresses. The protocol implementations live in `src/impl/net`.

The stack uses host-order IPv4 addresses in its internal and user syscall APIs.
Only wire headers use network byte order.

## Initialization

`kernel_main()` registers the network drivers, RTL8139 (QEMU's default card)
and RTL8111/8168 (the gigabit NIC on most desktop boards, `rtl8168.c`); the
network manager uses the first one whose card is present. Then it
initializes Ethernet, IP, UDP, TCP, and `net_syscall`. Both drivers are
polled. The RTL8168 driver has not been run on real hardware yet (QEMU has
no RTL8168), so `RTL8168:` lines in the serial log are the first thing to
check if networking does not come up on such a board. The NIC must be initialized before protocol traffic can
be sent. `network_manager_poll()` pumps received frames and is called from
blocking protocol operations and user polling wrappers.

The stack has bounded connection, listener, handle, and receive-queue tables.
The `SYS_ERR_BUSY` result means another caller currently owns a non-reentrant
network operation; retry it rather than treating it as a permanent failure.

## DHCP

The terminal `dhcp` command sends a DISCOVER, waits for an OFFER, sends a
REQUEST, and waits for an ACK. It configures:

- guest IPv4 address;
- netmask;
- gateway;
- DNS server.

DHCP is intentionally an operator action. A user `.run` program calling
`mos_net_dhcp()` receives `SYS_ERR_PERM` because changing the lease changes the
machine-wide interface configuration.

## DNS

`dns_resolve()` sends a UDP A-record query to the configured DNS server. The
resolver registers a temporary UDP handler, pumps the NIC while waiting, and
removes the handler when the query completes or times out.

The terminal `wget` command resolves a hostname when the URL does not contain a
numeric address. DNS failures are reported separately from TCP and TLS failures.

## TCP

TCP supports active connections, listeners, accept queues, retransmission,
ACKs, receive buffers, and bounded send windows. User programs receive integer
handles rather than raw `tcp_conn_t*` pointers. Handles are owned by the
creating process and are closed when the owner dies.

Client pattern:

```c
long h = mos_tcp_connect(ip, 80, 5000);
if (h > 0) {
    mos_tcp_send(h, request, request_len);
    mos_net_poll();
    mos_tcp_recv(h, buffer, sizeof buffer);
    mos_tcp_close(h);
}
```

Server pattern:

```c
long listener = mos_tcp_listen(8080, 4);
long client = mos_tcp_accept(listener, &peer_ip, &peer_port);
```

`mos_tcp_accept()` is non-blocking. It returns zero when the backlog is empty
and `SYS_ERR_AGAIN` is normalized to zero by the SDK wrapper. A server should
sleep briefly between attempts. `mos_tcp_handoff()` transfers an accepted
connection to a child process.

## UDP

A user program binds a UDP handle, receives queued datagrams, and sends to a
host-order destination address. Datagrams larger than the destination buffer
are truncated and the remainder is discarded.

Broadcast uses `SYSCALL_NET_IP_BROADCAST`. The QEMU user-mode network backend
does not forward LAN broadcasts beyond the guest, so broadcast discovery needs
a tap or bridged network configuration.

## TLS And Wget

The kernel has a TLS 1.3 client (`src/impl/net/tls13.c`) for `wget`, HTTPS time
sync and programs (`mos_tls13_connect()`, Mxplorer uses it). It speaks
`TLS_AES_128_GCM_SHA256` with X25519. The cryptography is MinimaSSL, which uses
BearSSL inside.

The server must prove who it is before any data is sent:

1. its certificate chain leads to a root in MinimaSSL's list (Mozilla's);
2. every certificate is in date, by this computer's clock;
3. the first one is for the host in the address;
4. the server signs the handshake with that certificate's key;
5. the Finished message matches.

If one of these fails there is no connection. `wget` prints the reason and
programs get `SYS_ERR_CERT`. A clock that is far off makes certificates look
expired: set it by hand or sync over `http://` first.

`wget --insecure` and `mos_tls13_connect_insecure()` skip checks 1-4. Then anyone
on the network path can pose as the server.

Limits: no TLS 1.2, no revocation checks, no certificates for IP addresses, and
no outside audit. See `SECURITY.md` in MinimaSSL.

The older `mos_tls_*` calls (KTLS, `src/impl/net/tls.c`) that Deliver uses are
**not secure**: the session key is sent unencrypted.

`make test-host` runs the client against good and bad servers. `tools/debug/https_test.sh`
does the same in QEMU.

# vSomeIP Tracing

Format of the messages written by the Trace Connector. For how to enable and filter tracing, see the Tracing section of [vsomeipConfiguration.md](vsomeipConfiguration.md#tracing).

## Trace header

Every traced message is preceded by a 10-byte trace header (big endian). With DLT it is the first argument of the network trace message; without DLT it is the first 10 bytes of the hex line. The protocol byte (6) selects how bytes 0-5 are read.

| Protocol (byte 6) | Bytes 0-1 | Bytes 2-3 | Bytes 4-5 | Byte 7 |
|---|---|---|---|---|
| `0` local (UDS or local TCP) | sending client | receiving client | peer TCP port, `0` for UDS or if not known | subscriber count |
| `1` udp, `2` tcp | peer IPv4 address (high half) | peer IPv4 address (low half) | peer port | subscriber count |

Bytes 8-9 hold the 16-bit-instance-id for every protocol.

- **sending / receiving client**: client ids at both ends of the local connection. The routing manager is `0x0000`; `0xFFFF` means the peer has not been assigned a client id yet.
- **subscriber count**: number of receivers the message was sent or forwarded to, clamped to 255. It is `1` for a message with a single receiver, including each line of a notification sent to local subscribers.
  - A notification received from another ECU and forwarded to local subscribers is traced as a `udp`/`tcp` line with the sending ECU's address and port, and the number of local subscribers it was handed to. Received notifications that reach no local subscriber are not traced.
  - A notification sent to remote subscribers is traced as one `tcp` line for the TCP targets and one `udp` line for the UDP targets, each with the sending server's own address and port instead of a peer, and the number of targets on that transport (a multicast target counts as one).
  - A notification from a local provider to local subscribers is traced as one `local` line per subscriber.
- The header carries no direction. For `local`, the client ids give it; otherwise it follows from the SOME/IP message type.
- For `udp`/`tcp`, bytes 0-5 are `0` where the peer is not known, and an IPv6 peer is written as `6.6.6.6`.
- Prior to 3.8.2, byte 7 was `1` for sent and `0` for received messages, and protocol `0` carried the peer IPv4 address in bytes 0-3.

## Examples

Without DLT, each traced message is one log line: the channel id, a colon, then the trace header and the SOME/IP message as hex bytes. With DLT it is a `nw_trace ipc` message whose two arguments hold the same bytes.

### Notification received from another ECU

```
TC: a0 30 c7 10 77 25 01 02 00 01 12 34 80 01 00 00 00 0c 00 00 00 05 01 01 02 00 de ad be ef
```

| Bytes | Field | Value |
|---|---|---|
| `a0 30 c7 10` | peer IPv4 address | `160.48.199.16`, the sending ECU |
| `77 25` | peer port | `30501` |
| `01` | protocol | `udp` |
| `02` | subscriber count | handed to two local subscribers |
| `00 01` | instance | `0x0001` |
| `12 34` | service | `0x1234` |
| `80 01` | method / event | `0x8001` |
| `00 00 00 0c` | length | `12`: 8 header bytes + 4 payload bytes |
| `00 00` | client | `0x0000` |
| `00 05` | session | `0x0005` |
| `01 01 02 00` | protocol version, interface version, message type, return code | message type `0x02` notification |
| `de ad be ef` | payload | |

### Local request

```
TC: 01 02 01 01 00 00 00 01 00 01 12 34 04 21 00 00 00 08 01 02 00 03 01 01 00 00
```

| Bytes | Field | Value |
|---|---|---|
| `01 02` | sending client | `0x0102` |
| `01 01` | receiving client | `0x0101` |
| `00 00` | peer TCP port | `0`, UDS |
| `00` | protocol | `local` |
| `01` | subscriber count | single receiver |
| `00 01` | instance | `0x0001` |
| `12 34` | service | `0x1234` |
| `04 21` | method / event | `0x0421` |
| `00 00 00 08` | length | `8`: no payload |
| `01 02` | client | `0x0102` |
| `00 03` | session | `0x0003` |
| `01 01 00 00` | protocol version, interface version, message type, return code | message type `0x00` request |

A message traced header-only, by a `header-only` filter or by the `full_logging_threshold` of the default filter, stops after the 16-byte SOME/IP header.

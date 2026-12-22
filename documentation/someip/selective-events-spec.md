# SOME/IP Selective Events Specification

## 1. Status and Scope

This document specifies the behaviour of selective events in boardnet communication using SOME/IP and SOME/IP-SD.

Selective events are an extension of the SOME/IP and SOME/IP-SD specification. The only known implementation is libvsomeip and its behaviour together with the original design draft (Annex A) were used as reference for this document.
This document supersedes all other references and is the authoritative spec for selective events.

## 2. Terms

See [glossary.md](glossary.md).

## 3. Requirements

**R01 Interoperability** Selective events are a proprietary extension. This specification gives no guarantee of interoperability with implementations that do not conform to it.

**R02 Selecting recipients** The server application shall be able to select any subset of the client applications currently subscribed to a selective event as recipients of each event. Each addressed client application receives its own copy of the event.

Info: Recipient selection criteria are part of the service interface and are out of scope.

**R03 Delivery to Client ID(s)** A selective event shall be delivered only to the addressed client application, identified by a known, nonzero Client ID.

Info: Delivery does not depend on the acknowledgment of the subscription. A client application can receive an event before its subscription result is reported.

**R04 Per-application subscription** Subscribing or unsubscribing one client application shall not change the subscription state of any other client application.

**R05 Selective eventgroup contents** An eventgroup that contains a selective event shall contain no other event.

**R06 Consistent configuration** The selective property of an event is part of the Franca interface definition. The server ECU and all client ECUs shall use the same interface definition.

**R07 Unicast only** Events of a selective eventgroup shall be sent by unicast.

**R08 Vehicle-wide uniqueness** Client IDs of client applications shall be unique in the vehicle network.

**R09 Reserved Client ID** A client ECU shall not list Client ID `0x0000` in a Selective option.

**R10 Shared subscription** A client ECU shall subscribe to a selective eventgroup of a server ECU with a single subscription, using one set of endpoint options, on behalf of all its client applications.

**R11 Client list** Each SubscribeEventgroup entry with TTL > 0 for a selective eventgroup shall reference a Selective option. The option shall list the Client IDs of all client applications on that ECU that are currently subscribed to the eventgroup, regardless of whether their subscription has been acknowledged.

**R12 Joining application** When a client application subscribes to a selective eventgroup to which its client ECU is already subscribed, the client ECU shall immediately send a SubscribeEventgroup entry with the updated client list. It shall not wait for the server ECU's next cyclic OfferService entry.

**R13 Processing event group entries** On receiving a SubscribeEventgroup entry with a Selective option for a selective eventgroup, the server ECU shall:
- renew the expiry (entry TTL) of the listed client IDs;
- ask the server application to accept each listed Client ID not yet subscribed;

**R14 No rejection** Rejecting a Client ID is not supported. The server ECU shall accept every listed Client ID.

**R15 ACK** The server ECU shall answer a SubscribeEventgroup entry of a selective eventgroup with a SubscribeEventgroupAck entry. The ACK shall reference exactly one Selective option, which lists all accepted Client IDs of the subscription.

**R16 Processing on the client ECU** The client ECU shall change the state of only the Client IDs listed in a received ACK, and inform only those client applications of the subscription request result.

**R17 Unsubscribe** When client applications unsubscribe, the client ECU shall send a StopSubscribeEventgroup entry referencing a Selective option that lists only the leaving Client ID(s).

**R18 Expiry** The server ECU shall expire the entire subscription for all its Client IDs when its TTL elapses without renewal.

**R19 Selective event** A selective event shall be a regular SOME/IP event message whose Client ID field is set to the Client ID of the addressed client application.

**R20 Multiple addressees** An event addressed to several client applications shall be sent as one SOME/IP message per client application.

----------------------------------------------------------------------------------

# Annex A. Original design draft (obsolete, informative purposes)

Note: The following is a translation of the original design proposal from German language, with its diagrams reproduced as in the Word document. The unspecified option type (`??`) and the reserved fields are retained as shown in the source. This translation was done for informative purposes and is overridden by the specification in this document.

### SOME/IP and "Selective Broadcasts"

In order to implement "selective broadcasts" over SOME/IP, answers must be provided for the following questions:

1. How can the service side determine which clients (applications) are subscribed?
2. How can the client side decide which client (which application) should receive a SOME/IP event?

### Regarding Question 1

- Clients (applications) are identified by a new "Selective" option associated with the subscription entry.
- To evaluate the "Selective" option, several eventgroups containing the SOME/IP event must be defined, because distinguishable subscription entries are needed. Each subscription entry is associated with a combination of an IP endpoint option and a "Selective" option, so that the service side knows the mapping from clients (applications) to IP endpoint(s).
- Format of the "Selective" option:

```text
---------------------------------------------------------------------------------------------------
| 00 01 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 |
---------------------------------------------------------------------------------------------------
|                    Length=5                    |        Type=??        |       Reserved=0       |
---------------------------------------------------------------------------------------------------
|                    ClientId                    |                   Reserved=0                   |
---------------------------------------------------------------------------------------------------
```

### Regarding Question 2

**Alternative A:** Each client is assigned a unique endpoint. The mapping from client (application) to endpoint is known from the combination of IP endpoint option(s) and "Selective" option attached to the subscription entries, allowing the service side to send events to specific clients (applications).

**Alternative B:** All clients on an ECU use the same endpoint. Clients are addressed by setting the Client ID of the target application in the SOME/IP header of the transmitted event.

- The advantage of this alternative is that no distinguishable subscription entries, and therefore no separate eventgroups, are necessary.
- The "Selective" option could be defined so that only one option is needed per subscription entry:

```text
---------------------------------------------------------------------------------------------------
| 00 01 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 |
---------------------------------------------------------------------------------------------------
|              Length=1+2*#Clients               |        Type=??        |       Reserved=0       |
---------------------------------------------------------------------------------------------------
|                   ClientId 1                   |                   ClientId 2                   |
---------------------------------------------------------------------------------------------------
|                                               ...                                               |
---------------------------------------------------------------------------------------------------
|                  ClientId N-1                  |             ClientId N / Reserved              |
---------------------------------------------------------------------------------------------------
```

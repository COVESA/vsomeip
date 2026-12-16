# SOME/IP protocol

## Terms

See [glossary.md](glossary.md).

## SOME/IP selective events

Selective events are an extension to the SOME/IP and SOME/IP-SD specification which enables Franca selective subscriptions support.

Selective events let a server application choose which client applications receive an event. Unlike a regular event, a selective event can be sent to one or more client applications without reaching all of them.
The recipient selection happens in the server application and typically needs support in the service interface definition. For example, one can provide in Franca in addition to the selective *broadcast* a registration method with a filter parameter: depending on filter, different content is sent to different Client IDs.

On the SOME/IP-SD side, the extension adds a new option, the "Selective" option, which holds one or more Client IDs. It lets a client ECU share a single subscription to a selective event between multiple client applications, and lets the server ECU associate each Client ID with that subscription.

### Subscriptions

When a client application subscribes, the client ECU informs the server ECU, which asks the server application to accept that client application. Once the server application accepts, the server ECU acknowledges the subscription for that Client ID.
Important limitation: while the API technically allows accepting or rejecting subscriptions, **rejection is not possible** at implementation level.

If a client application joins an existing shared subscription, the client ECU sends the updated Client ID list to the server ECU.

The client ECU renews subscriptions on behalf of its client applications. Each renewal lists all Client IDs currently sharing the subscription. A single Client ID is removed only by an explicit unsubscribe.

Subscribing, acknowledging and unsubscribing one Client ID does not change the state of the other Client IDs sharing the subscription. Expiry is the exception: a subscription that is not renewed expires after its TTL, and all its Client IDs expire with it.

### Event delivery

For each selective event, the server application notifies the selected client applications one by one.
The server ECU sends one SOME/IP message per addressed client application by unicast to the endpoints of the subscription that contains its Client ID.
Delivery does not wait for the acknowledgment of the subscription. A client application can receive an event as soon as the server ECU has registered its subscription, possibly before the acknowledgment.

In this example, client applications A, B and C are subscribed, but only client applications A and B are selected:

```mermaid
---
title: Selective event on a shared client ECU
---
sequenceDiagram
    participant server_app as Server application
    participant server as Server ECU
    participant client as Client ECU
    participant app_a as Client application A
    participant app_b as Client application B
    participant app_c as Client application C

    server_app->>server: Notify client applications A and B

    Note over server: Two separate SOME/IP messages,<br/>although A and B share the client ECU
    server->>client: Message 1: unicast (Client ID A)
    client->>app_a: Deliver message 1

    server->>client: Message 2: unicast (Client ID B)
    client->>app_b: Deliver message 2

    Note over app_c: Not selected, no delivery
```

### Deployment and configuration

Noteworthy configuration details:

- The server and client ECUs require support for the selective extension.
- In Franca, a selective event is declared as a `selective` broadcast. Its eventgroup must contain exactly that one event.
- Client IDs of client applications must be nonzero and unique across the vehicle, otherwise events can reach an unintended client application or get dropped.
- Transport choices of the server ECU and client ECUs also need to match. A single transport per selective event is recommended to avoid duplicate delivery over TCP and UDP. The ECU's vsomeip configuration can override the application transport choice, so deployment and configuration need to be coordinated.

Selective delivery does not provide authentication, access control or confidentiality.

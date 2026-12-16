# SOME/IP Glossary

| Term | Meaning |
|---|---|
| ECU | A control unit where the vSomeIP daemon (vsomeipd) acts as SOME/IP routing manager. |
| Server ECU | The ECU offering the service instance that contains the selective event. Corresponds to *server* in the open SOME/IP specification. |
| Client ECU | An ECU hosting one or more client applications. Corresponds to *client* in the open SOME/IP specification. |
| Server application | The application on the server ECU that implements the service. |
| Client application | An application that subscribes to a selective event. |
| Client ID | Integer identifier of an application, as used in the SOME/IP Request ID. |
| Selective event | An event (in Franca, a broadcast with the `selective` modifier) that is addressed to individual client applications. |
| Selective eventgroup | An eventgroup containing exactly one event, which is a selective event. |
| Selective option | A SOME/IP-SD option referenced by an eventgroup entry. Depending on entry type it lists subscribed, accepted or unsubscribed Client IDs. |
| Endpoint | The combination of IP address, layer 4 protocol and port number, as defined in the open SOME/IP specification. |
| Renewal | A SubscribeEventgroup entry (TTL > 0) for an existing subscription, sent by the client ECU in reaction to the server ECU's cyclic OfferService. |

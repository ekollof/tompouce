---
title: "Privacy"
description: "No accounts, minimal logs, ciphertext only."
---
- **No accounts.** No usernames, passwords, or email addresses exist on this server. Access is by capability: the invite link or the join code plus passphrase.
- **Content is ciphertext.** Code, text, names, chat and sample lists are sealed with the room key, which the server never holds.
- **Public lobbies are the exception.** The four always-live lobby rooms are plaintext, not encrypted — anyone can join, so there is no key to hold. They reset to empty once the last person has left and the room has sat idle for 5 minutes. Everything else on this page applies to them: no accounts, minimal logs, no analytics.
- **Public lobbies are the exception.** The four always-live lobby rooms are plaintext, not encrypted — anyone can join, so there is no key to hold. They reset to empty once the last person has left and the room has sat idle for 5 minutes. Everything else on this page applies to them: no accounts, minimal logs, no analytics.
- **Metadata is minimal.** The server necessarily learns opaque room and member ids, roles, connection counts, message sizes and timing. Operational logs keep no room ids at info level and no keys, codes, or names. IP addresses are masked to /24 (IPv4) or /56 (IPv6) and kept for at most 7 days.
- **Status pages show counts only.** `/healthz` and `/metrics` report aggregate numbers (rooms, members, connections, uptime, rate-limit drops) — no names, room ids, addresses, or keys. The front page reads those counts with JavaScript; nothing identifying leaves your browser.
- **No analytics.** No trackers, no third-party code on these pages.
- **You can hide further.** Nothing stops you reaching this instance over a VPN or Tor.

Questions about this text: contact the operator (see [rules & abuse]({{< relref "/abuse.md" >}})).

---
title: "Joining a room"
description: "Invite links, browser join codes, and the consent prompt."
weight: 2
---
## What the host sends you

Either an **invite link** (starts with `https://bakery.andrath.nl/j/…`) or a **join code plus a passphrase** (the code looks like `K7QF-92XM-PD4T`). The link already contains everything; the code needs its passphrase, which arrives separately.

## Paste an invite link into Tompouce

Press F2 and type one of these:

```
/collab join https://bakery.andrath.nl/j/…
/join https://bakery.andrath.nl/j/…
```

If your desktop registered the `tompouce://` handler at install time, clicking an invite link in a browser opens Tompouce with the same flow:

```
tompouce --join 'tompouce://join/bakery.andrath.nl/…'
```

Automated runs can pass `--noconfirm` to skip the consent prompt. The explicit host allowlist still applies.

## Redeem a join code in the browser

Open the room's join page:

```
https://bakery.andrath.nl/j/<room>
```

Enter the code and its separate passphrase. The page unwraps the invite locally and offers a native Tompouce link; copy that link into the client. The server never receives the passphrase or the unwrapped invite secret.

## Read the consent prompt

Before anything connects, Tompouce shows the host, the room id, your role, and the **owner fingerprint**. Compare the fingerprint with the value the owner reads out — that is what defeats a swapped or forwarded link. One prompt at a time; nothing joins silently.

## Inside

- Your slots are yours; slot 0 is shared. F7 shows the room roster, F9 lists the slots, and Ctrl+N / Ctrl+B move the focus. `/collab status` lists slots and members.
- Evaluate with F5 as usual — everyone hears it at the same shared instant.
- `/collab status` reports clock epsilon, drift, maximum delay and the audio fit.
- `/collab leave` leaves. Rejoin with the same invite while it is still valid.

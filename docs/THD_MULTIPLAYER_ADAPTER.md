<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# THD multiplayer adapter

Status: implementation draft on `feature/thd-mp-adapter`, based on `feature/thd-integration`.

This document records the adapter boundary and the current validation state. A successful build is not yet claimed.

## Existing transport reused

THD already owns the P2P UDP port, reader thread, PS4 vport queues, STUN, relay framing and hole-punching. The adapter must reuse these pieces; it must not create a second UDP stack.

## Raw BBHOST signaling wire

- Magic: `FE 62 62 73` (`0xFE, 'b', 'b', 's'`).
- Fixed control packet: 46 bytes.
- Byte 4: control kind; byte 5: reason.
- Bytes 6..21: sender Online ID.
- Bytes 22..37: receiver Online ID.
- Bytes 38..45: nonce.
- TX must not add the PS4 P2P vport header.
- If the existing relay is selected for the destination, TX uses the existing relay envelope.
- RX strips the relay envelope first, then recognizes the raw signaling magic before PS4 P2P/vport parsing.

The wire constants live in `thd_internal.h` so TX and RX cannot silently drift.

## Adapter entry points

- `P2pSignalSendTo(addr, port, data, len)`: raw signaling TX over the existing P2P socket and relay.
- `SignalingControl(data, len, addr, port)`: receives a decoded raw signaling datagram on the signaling dispatcher.
- `SignalingMatching2Connect/Stop`: attaches or detaches Matching2's use of a peer transport.
- `SignalingTransportStatus/Epoch`: exposes real transport state and generation to Matching2.

## Transport state

The per-peer transport manager handles ActivationRequest/Ack, Established, Close, Offer, Accept, Check and CheckAck. It retries the active handshake every 500 ms and times out after 30 seconds.

Status exposed to the game:
- 0: no active transport.
- 1: pending transport/handshake.
- 2: transport established.

A transport is shared by all signaling connections to the same Online ID. Deactivating one connection must not close a transport while another signaling connection or Matching2 still uses it.

Transport generations are monotonically assigned. Delayed ESTABLISHED/DEAD callbacks carry or validate the generation so an old timer cannot announce a newer connection.

## Matching2 lifecycle

- Room membership starts a transport handshake; membership alone no longer emits a synthetic ESTABLISHED event.
- Matching2 ESTABLISHED is emitted only after transport status is 2 and the 1-second Matching2 delay.
- Remote member departure closes that peer transport and emits Matching2 DEAD for the corresponding member.
- On local LeaveRoom, peers with no live signaling connection receive DEAD immediately. If a signaling connection is still live, the callback is retained and delivered after the final connection closes (or its context is deleted).
- Destroy/reset paths must preserve that deferred callback snapshot until it is delivered.

## Required validation

These tests are not yet implemented or executed:

- D: delayed ESTABLISHED/ACTIVE followed by DEAD; stale positive callbacks must be rejected and DEAD delivered once.
- E1: LeaveRoom followed by DeactivateConnection; deferred Matching2 DEAD must not be lost.
- E2: two signaling connections share one transport; closing one must leave the other active.
- E3: closing the final user sends Close only for an established transport.
- F: reset/dead followed by a new transport generation; old callbacks must not affect the new connection.
- G: DEAD pending while Matching2 context is destroyed; callback snapshot must survive.
- H: a slow server-side address resolve must not hold the signaling mutex or mutate a newer connection generation.
- Wire test: confirm 46-byte raw TX/RX, correct magic, no PS4 vport header, and correct relay envelope behavior.
- Runtime test: two Bloodborne clients join the same room, complete the real handshake, exchange game P2P traffic, and cleanly leave.

## Current validation boundary

Source-level structural review has been performed. The GitHub Actions workflow is configured for this adapter branch and PR target, but no workflow run is associated with the connector-created commits yet. No compile, runtime, or in-game multiplayer success is claimed until those checks actually run.

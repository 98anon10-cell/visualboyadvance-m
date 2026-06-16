# Quetzal network link branch

This branch is a first pass at making GBA cable socket linking less fragile over
VPN links such as Radmin VPN.

## Problem observed

Pokemon Quetzal can reach `All players connected` in VBA-M, while the game
itself desyncs: one player enters multiplayer and sees the other player, while
the host remains on the `Press A to start` screen.

The socket cable path used fixed 50 ms waits for GBA cable packets. If a packet
arrived late or in multiple TCP reads, the emulator could keep going with stale
or partial link data. That is dangerous for games that require tight link cable
synchronization.

## Changes

- Use the configured link timeout for GBA cable socket packet reads.
- Read full cable packets before processing them.
- Treat incomplete or invalid cable packets as link errors instead of silent
  desyncs.
- Default network link timeout is now 5000 ms.
- The fast link protocol default is disabled.

## Test target

1. Both players use the same build from this branch.
2. Both players use the exact same ROM hash.
3. Radmin VPN must show direct/pingable peers.
4. VBA-M link type must be Cable.
5. Host starts network link with 2 players on port 5738.
6. Client connects to the host's Radmin VPN IP.
7. Both enter Quetzal `MPLAYER`, select 2 players, and press GBA A.

This is not a full rewrite of VBA-M netplay. It is a conservative diagnostic
patch for the current TCP cable implementation.

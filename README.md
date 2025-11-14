<!--
  SPDX-FileCopyrightText: 2025 Frank Hunleth
  SPDX-License-Identifier: CC-BY-4.0
-->

# PeerBridge

[![Hex version](https://img.shields.io/hexpm/v/peer_bridge.svg "Hex version")](https://hex.pm/packages/peer_bridge)
[![CircleCI](https://dl.circleci.com/status-badge/img/gh/fhunleth/peer_bridge/tree/main.svg?style=svg)](https://dl.circleci.com/status-badge/redirect/gh/fhunleth/peer_bridge/tree/main)
[![REUSE status](https://api.reuse.software/badge/github.com/fhunleth/peer_bridge)](https://api.reuse.software/info/github.com/fhunleth/peer_bridge)

**THIS IS HIGHLY EXPERIMENTAL CODE THAT WILL CHANGE. DOCUMENTATION IS MISSING IN MANY PLACES**

PeerBridge supports using Erlang's
[`peer`](https://www.erlang.org/docs/28/apps/stdlib/peer.html) module to control
Nerves devices.

Off-the-shelf, `peer` wants to be able to start child Erlang nodes, but this
isn't possible without help it's not as simple as running a child OS process
with Nerves. Even when running Nerves under QEMU, this requires coordination.

PeerBridge provides a small native executable that handles communication from
the parent Erlang node to the embedded child Erlang node via a tty. For real
hardware, the tty would be a UART connection to the target. For QEMU, it's the
default stdio tty that would be showing the IEx prompt when not using `peer`.

Some high level features:

* Decoupled connection so embedded target and the controlling Erlang node don't
  need to be started at the same time
* Data retransmission on corruption to allow usage of debug UARTs without
  worrying about U-Boot and kernel log messages breaking the connection
* OS process chaining to make QEMU use possible with only `peer` start options

## Installation

**This part is in flux and will continue to be simplified**

The first step is to add `:peer_bridge` to your Nerves project's `mix`
dependencies.

```elixir
  {:peer_bridge, github: "fhunleth/peer_bridge"}
```

Then in the `mix.exs` `release/0` function, add the following to install
the `peer_bridge` to a fixed location:

```elixir
  def release do
    [
      ...
      steps: [&Nerves.Release.init/1, &install_peer_bridge/1, :assemble],
      ...
    ]
  end

  defp install_peer_bridge(release) do
    peer_bridge_app = release.applications[:peer_bridge]

    bin_dir = Path.join(release.path, "bin")
    File.mkdir_p!(bin_dir)

    # Symlink the versioned peer_bridge binary to a known location for erlinit
    target = Path.join(bin_dir, "peer_bridge")
    source = Path.join(["..", "lib", "peer_bridge-#{peer_bridge_app[:vsn]}", "priv", "peer_bridge"])

    _ = File.rm(target)
    File.ln_s!(source, target)

    release
  end
```

Edit your `rootfs_overlay/etc/erlinit.config` to run `peer_bridge`. Remove any
other `-s` options.

```
 -s "/srv/erlang/bin/peer_bridge"
```

The next step is to get `-user peer` in the `rel/vm.args.eex`. There are options
for doing this depending on whether you're using QEMU or not and the best way
has not been refined yet.

## Using

Instructions TBD

## Reliable communications protocol

This uses a relatively simple stop-and-wait communication protocol that benefits
greatly from the MiniBitty serial protocol design documentation (currently
private at [github.com/jetperch](https://github.com/jetperch/). Thanks to
@mliberty1 for early access. I made numerous changes for implementation
expediency including removing selective repeat ARQ and features that make
MiniBitty very low overhead on microcontrollers. I intend to correct this in the
future. Luckily this is transparent to use of `peer_bridge`. Communication will
just get faster as these are made.


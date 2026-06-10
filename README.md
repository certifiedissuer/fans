# fans

Simple, fast fan control for Apple Silicon MacBooks (M1–M4). One small C
binary, no dependencies — talks directly to the SMC.

## Install (once)

With [Homebrew](https://brew.sh):

```sh
brew tap certifiedissuer/fans
brew install fans
sudo fans install
```

Or as a one-liner (builds from source, asks for your password once):

```sh
curl -fsSL https://raw.githubusercontent.com/certifiedissuer/fans/main/install.sh | sh
```

Or from a clone of this repo:

```sh
make
sudo ./fans install
```

This copies `fans` to `/usr/local/bin` and installs a LaunchDaemon that
starts at every boot (before login) and keeps your preset enforced forever —
including after sleep/wake, when macOS likes to reset fan mode.

> If you use **Macs Fan Control** or a similar app, quit it first — two fan
> controllers will fight over the SMC.

## Use

```sh
fans status      # fans, temperature, current preset
fans auto        # macOS controls the fans (default)
fans quiet       # 20% of each fan's range
fans medium      # 50%
fans high        # 75%
fans max         # 100%
fans set 65      # any percent 0–100
```

After install, switching presets needs **no sudo** (admin users) — the
command saves the preset and the daemon applies it within 5 seconds.
Presets persist across reboots.

## Safety

The daemon checks every temperature sensor every 5 seconds. If anything
reaches **92°C** it forces the fans to 100% regardless of preset, and
returns to your preset once everything cools below **80°C**. If the daemon
is ever stopped, it hands the fans back to macOS automatic control on exit.

## Uninstall

```sh
sudo fans uninstall
```

Removes the daemon, config, and binary, and restores automatic fan control.

## Files

| Path | Purpose |
|---|---|
| `/usr/local/bin/fans` | the tool |
| `/usr/local/etc/fans.conf` | current preset |
| `/Library/LaunchDaemons/com.fans.daemon.plist` | runs daemon at boot |
| `/var/log/fans.log` | daemon log |

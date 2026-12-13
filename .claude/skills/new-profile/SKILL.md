---
name: new-profile
description: Add or change an OpenComfort AC profile (a JSON file in profiles/ plus its entry in profiles/index.json) so the firmware supports another air-conditioner brand or model. Use when the user asks to support a new AC, add a profile, add models to a profile, or fix a profile's frames, commands or polling.
---

# Add or change an AC profile

A profile tells the AC module how to talk to one air-conditioner family. Profiles are
**data, not firmware**: the Profiles workflow signs `profiles/` on every push to `main`
and devices download the signed copy. No firmware build is needed.

Read `docs/profiles.md` before you start, and use `profiles/mhi.json` as the
reference. Parsing is in `main/src/Modules/Ac/AcProtocolEngine.cpp` (`loadFromJson`),
and the limits are in `main/src/Modules/Ac/AcState.hpp`. When the docs and the code
disagree, the code is right; fix the docs in the same change.

## 1. Get the protocol facts first

Ask the user for anything below that they have not given. Do not invent byte values:
a wrong frame can make a real unit behave unexpectedly.

- Bus: `spi`, `uart` or `can`, plus its settings (SPI mode and clock, or UART baud).
- Frame size in bytes (32 at most).
- The bytes for power, mode, setpoint and fan, and for vanes if the unit has them.
- The poll requests and how to decode each reply.
- Where the facts come from: community docs, or a capture of the unit and its wired remote.

## 2. Write `profiles/<file>.json`

| Field | Rule |
|---|---|
| `schemaVersion` | `1` |
| `profileId` | Stable, lowercase with `_`. Never rename it after release: devices store it in their configuration |
| `profileVersion` | Semver. Raise it on **every** change, or devices keep the old copy |
| `protocol.bus` | `spi`, `uart` or `can`. Also `mode` (`mode0`-`mode3`) and `frequencyHz` for SPI, or `baudRate` for UART. The board caps these (1 MHz SPI, 115200 baud on rev-A) |
| `frameSize` | 1-32 |
| `capabilities` | `minTemp`, `maxTemp`, `modes` (from `off cool heat dry fan auto`), and optionally `vanes: [{"name": "swing", "code": "0A"}]` (at most 8, names up to 11 characters) |
| `commands` | `set_power`, `set_mode`, `set_temperature`, `set_fan_speed`, plus `set_vanes` when vanes are listed. Each holds up to 8 steps on `DB0`…`DB{frameSize-1}`: `{"field", "value"}` or `{"field", "binary_or": [...]}` |
| `data` | Up to 24 poll requests: `{"name", "bytes": [...]}`. Optional fields: `reports` (`roomTemp setTemp power mode fan vanes compressor`), `byte` (reply byte 0-7), `mask` (hex), `scale` and `offset` (numbers), and `map` (`{"<hex>": "<mode, fan or vane name>"}`, up to 12 entries) |

Bytes are two-character hex strings. Tokens are `$POWER`, `$MODE`, `$TEMP`, `$FAN` and
`$VANES`. Their encodings are in `docs/profiles.md`.

A profile can only reuse the generic frame engine. If the protocol needs its own
checksum, timing or a clock-slave link (like MHI's `MhiLink`), JSON cannot express it.
Stop and tell the user that this needs firmware work; see the `new-module` skill.

## 3. List it in `profiles/index.json`

Add `{id, make, makeName, models, bus, profileVersion, file}`:

- `id` and `profileVersion` must match the profile.
- Use 1-8 models. Each `"<id>|<model>"` must be at most 48 bytes.
- `file` is a plain file name in `profiles/`.
- The catalog holds at most 16 entries and 48 KiB.

When you change an existing profile, raise `profileVersion` in both files.

## 4. Validate locally

Build and check the catalog with a throwaway key in the scratchpad. Never commit a key.

```bash
tmp=$(mktemp -d)
openssl ecparam -name prime256v1 -genkey -noout -out "$tmp/key.pem"
python3 scripts/build-profile-catalog.py --key "$tmp/key.pem" \
  --base-url https://example.invalid/profiles --out "$tmp/site"
python3 -m json.tool profiles/<file>.json >/dev/null
```

The script checks the catalog limits, but it does not check the profile's commands. Read
`loadFromJson` and confirm that every field and token you used is parsed. Unknown keys
are ignored without an error. A profile with no commands fails to load on the device.

If a field needs engine support (a new token, report or step type), add it to
`AcProtocolEngine.cpp` with a test in `main/test/test_ac_protocol_engine.cpp`, update
`docs/profiles.md`, and run `idf.py build` and `./scripts/run-unit-tests.sh`. Old
firmware ignores the new field, so say what devices on older firmware will do.

## 5. Hand off

- Do not claim the profile works on a unit. That needs a hardware test: run setup,
  select the model, and compare the frames on a logic analyser with the original remote.
- In the pull request, list the models tested, the connector and any limitations.
- A merge to `main` publishes the profile. Devices fetch the new version at their next boot.

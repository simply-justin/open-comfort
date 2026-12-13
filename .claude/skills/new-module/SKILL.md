---
name: new-module
description: Add a new OpenComfort module (a device type behind IModule, such as a heat pump or ventilation unit), or a dedicated protocol link inside the AC module for a family that a JSON profile cannot describe. Use when the user asks to create a module, add a device type, or support hardware that needs C++ rather than a profile.
---

# Add a module

First decide which kind of change this is. Ask the user if it is unclear.

| Need | Change |
|---|---|
| Another AC whose frames fit the generic engine | No module. Use the `new-profile` skill |
| An AC family that needs its own codec, checksum or timing (like MHI CNS) | A **protocol link** inside the AC module (section A) |
| A different device type | A **new module** (section B) |

Read `docs/architecture.md` and `AGENTS.md` first. Follow these rules in both cases:

- Pins come only from `BoardDefinition` in `main/src/Product/ProductDefinition.cpp`.
  Protocol values come from profiles. Never hard-code either in reusable code.
- Only the application task touches the bus. Connectors go through `RuntimeController`.
- Check every ESP-IDF return value that affects safe operation. Never block forever in a
  task: use timeouts. Each function's stack must stay under 4 KB (`-Werror=stack-usage=4096`).
- Register every new `.cpp` file in `main/CMakeLists.txt`, and new tests in
  `main/test/CMakeLists.txt`.

## A. Protocol link inside the AC module

Copy the shape of `main/src/Modules/Ac/MhiLink.{hpp,cpp}`:

1. Add a namespace with `start(pins, …)` and `exchange(const AcDesiredState* desired, AcReportedState& out)`.
   It must validate frames (checksum or signature) before it trusts or sends them.
2. In `AcModule::bootstrap()` (`Ac.cpp`), select it by profile id and bus, as `mhiLink_`
   does. Branch on it in `applyRuntimeDesired` and in the poll in `run()`.
3. If it needs other wiring, add it to `BoardDefinition` and document the pins in
   `docs/architecture.md` (the Board definition table).
4. Add the profile with the `new-profile` skill. The profile still supplies capabilities
   and the catalog entry.
5. Document the protocol in `docs/profiles.md`, as the MHI section does.

## B. New device type

`IModule` (`main/src/Modules/IModule.hpp`) is still shaped around the AC:
`applyRuntimeDesired(const AcDesiredState&)` and `RuntimeSnapshot`. The runtime
controller, the MQTT and Matter connectors, and `runtime.js` also assume an AC.
**Stop and agree the design with the user** before you write code. Agree whether to
make the state generic or add a type-specific path, and which connectors the device
needs. Then do these steps:

1. **Kconfig**: in `main/Kconfig.projbuild`, add `config OPENCOMFORT_MODULE_<NAME>` to
   `choice OPENCOMFORT_MODULE`.
2. **Kind**: add an entry to `ModuleKind` and to `toString()` in
   `main/src/Product/ModuleKind.hpp`. Never renumber existing values, because they are
   persisted in NVS.
3. **Product**: in `currentProduct()`, add an `#elif CONFIG_OPENCOMFORT_MODULE_<NAME>`
   branch with the module kind and its allowed buses.
4. **Module**: put the code in `main/src/Modules/<Name>/`, as a `final` class that
   implements `IModule`. In `bootstrap()`, open the bus with
   `BusFactory::merge` → `validateConfig` → `createOpen`, as `AcModule` does. Leave
   `isBooted()` false on any failure: the application then restarts and logs the cause.
5. **Factory**: add a case to `ModuleFactory::create`.
6. **Setup**: in `main/src/Setup/`, add a setup provider that implements `ISetupProvider`
   and a branch in `currentSetupProvider()`. Keep the schema within the limits in
   `SetupSchema.hpp`. The setup page renders the schema; change `main/www/js/app.js`
   only if a new field type is needed.
7. **Configuration**: add module settings in `main/src/Config/UserConfig.hpp`. A
   change to the persisted layout needs a `kUserConfigSchemaVersion` bump and a migration
   in `UserConfigStore.cpp`, and a note in `docs/configuration.md`.
8. **Tests**: add Unity tests in `main/test/` for parsing, validation and state logic.
9. **Docs**: update the Extending table and the diagrams in `docs/architecture.md`.

## Validate

```bash
idf.py build                    # default module
./scripts/run-unit-tests.sh     # QEMU; needs qemu-xtensa
```

For a new module, also build with it selected (`idf.py menuconfig` → OpenComfort
Product → Product module). Do not commit the generated `sdkconfig`. Never flash a
connected device as routine validation. Do not claim bus or device behaviour works until
it has been tested on an ESP32-S3 with the real equipment. Say so in the hand-off.

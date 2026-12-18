# Expansion modules

reGoggles has two expansion ports for adding cameras, depth sensing, and I/O.
Every official module is full-stack open source, with hardware design files
under CERN-OHL-W-2.0 and software under Apache-2.0.

<Diagram
  src="/diagrams/expansion-ports.svg"
  alt="Expansion ports diagram showing the main unit, the vision expansion port with the Vision Module, and the general expansion port with the General Module, ToF module, or SD and custom modules"
  caption="Two expansion ports: the vision port takes a second camera and IMU; the general port takes ToF, the SAMD21 I/O module, or a custom module."
/>

<div class="module-images">
  <figure>
    <img src="/images/expansion-modules.jpg" alt="General and Vision expansion modules" />
    <figcaption>Expansion modules — General I/O and Vision (second camera + IMU)</figcaption>
  </figure>
</div>

<div class="module-images">
  <figure>
    <img src="/images/vision-module-dimensions.jpg" alt="Vision Module mechanical dimensions in millimetres" />
    <figcaption>Vision Module dimensions (mm)</figcaption>
  </figure>
  <figure>
    <img src="/images/general-module-dimensions.jpg" alt="General Module mechanical dimensions in millimetres" />
    <figcaption>General Module dimensions (mm)</figcaption>
  </figure>
</div>

## Modules

| Module | What it does | Hardware license | Software license | Status |
| --- | --- | --- | --- | --- |
| Vision Module | Adds a second camera and IMU for stereo video, depth sensing, and visual-inertial data capture | CERN-OHL-W-2.0 | Apache-2.0 | In progress — opening 2027-01 |
| General Module | Adds an SAMD21 MCU providing 8 GPIO, 4 ADC, and 4 PWM channels for external sensors and peripherals | CERN-OHL-W-2.0 | Apache-2.0 | In progress — opening 2027-01 |
| MIPI ToF module | Adds ToF depth sensing, pairing with the built-in camera (`cam 0`); it shares the external camera's MIPI path and cannot be used at the same time as `cam 1` | CERN-OHL-W-2.0 | Apache-2.0 | Supported — 0.1.0 |

## Ports

- **Vision expansion port:** MIPI CSI B for a second camera and IMU, or a
  custom module.
- **General expansion port:** MIPI CSI B for ToF, an SD card, or a custom
  module.

Module presence and power are reported through `sys.modules` and
`sys.peripherals`. Power each slot with `sys.module.power`, and use the
[I/O expansion API](/reference/hardware/expansion-io) for the General
Module's GPIO, PWM, ADC, and downstream I2C channels.

See [Hardware](/start/hardware) for the main unit and
[Roadmap](/project/roadmap) for module milestones.

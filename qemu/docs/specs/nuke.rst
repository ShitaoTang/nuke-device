
NUKE device
===========

..
   Copyright (c) 2026
   
   This document is licensed under the GPLv2 (or later).

This is an educational device that simulates a nuclear missile launch console.
It demonstrates MMIO register access, a hardware state machine, DMA from guest
memory, a countdown timer, and MSI/INTx interrupt delivery.

The device is designed as a teaching tool for understanding QEMU's device model
and writing Linux PCI drivers. Students are expected to write a driver that
controls the device through its MMIO registers, handles interrupts, and
manages DMA buffers.

Command line switches
---------------------

``-device nuke``
    No additional parameters. The device uses a fixed DMA mask of 28 bits
    (256 MiB).

PCI specs
---------

PCI ID:
   ``1234:11e9``

PCI Region 0:
   I/O memory, 4 KB in size. All device communication happens through this
   MMIO region.

MMIO area spec
--------------

Only ``size == 4`` or ``size == 8`` accesses are allowed. 4-byte access is
the minimum.

0x00 (RO) : identification
            Fixed value ``0x4E554B45`` ("NUKE" in ASCII).

0x04 (RO) : status register
            Bitwise OR of:

            0x01
              ARMED -- device has been armed and is awaiting launch
            0x02
              COUNTING -- countdown is in progress
            0x04
              DONE -- launch completed, result is available
            0x08
              ABORTED -- launch was aborted

0x08 (WO) : command register
            Writing triggers actions. Bitwise OR of:

            0x01
              ARM -- transition from IDLE to ARMED state.
              Requires DMA_ADDR to be set beforehand.
            0x02
              LAUNCH -- begin countdown. Valid only from ARMED state.
              The device will DMA-read the payload from guest memory
              at this moment, then start the countdown timer.
            0x04
              ABORT -- cancel the operation.
              From ARMED: returns to IDLE (no interrupt).
              From COUNTING: stops timer, transitions to ABORTED,
              and raises an interrupt if IEN is set.
            0x08
              IEN -- interrupt enable. This bit is latched on every
              write to the command register. When set, the device
              raises an interrupt on completion or abort.

0x0C (RO) : interrupt status register
            Bitwise OR of:

            0x01
              COMPLETE -- launch countdown finished
            0x02
              ABORTED -- launch was aborted

0x10 (RW) : DMA source address (low 32 bits)
            The guest-physical address of the payload buffer.
            A full 64-bit write sets the entire address at once.
            A 32-bit write updates only the low 32 bits.
            Writes are ignored while COUNTING.

0x14 (RW) : DMA source address (high 32 bits)
            32-bit write only. Updates the upper 32 bits of the DMA
            address. Writes are ignored while COUNTING.

0x18 (RW) : DMA transfer length
            Number of bytes to read from guest memory (max 4096).
            Writes are masked to 12 bits (0xFFF).
            Writes are ignored while COUNTING.

0x1C (RO) : result register
            XOR checksum of the DMA payload, computed when LAUNCH is
            issued. This serves as a "damage assessment" value.

0x20 (RW) : countdown register
            Before launch: write the initial countdown value (in
            simulated seconds).
            During countdown: reads return the current remaining ticks.
            After completion: reads return 0.
            Writes are ignored while COUNTING.

0x60 (WO) : interrupt raise register
            Manually raise an interrupt for testing. The written value
            is ORed into the interrupt status register.

0x64 (WO) : interrupt acknowledge register
            Clear interrupt sources. The written value is cleared from
            the interrupt status register. This must be done from the
            ISR to deassert the interrupt line.

State machine
-------------

::

    IDLE ──[ARM cmd]──▶ ARMED ──[LAUNCH cmd]──▶ COUNTING ──[timer expires]──▶ DONE
      ▲                    │                        │
      └────[ABORT cmd]─────┘                        │
                         └────[ABORT cmd]──────────▶ ABORTED

- **IDLE** (status = 0x00): The device powers on in this state. Accepts the
  ARM command (requires DMA_ADDR to be set).
- **ARMED** (status = 0x01): DMA address and length have been configured.
  Accepts LAUNCH (starts countdown) or ABORT (returns to IDLE).
- **COUNTING** (status = 0x02): Countdown timer is running. The timer ticks
  every simulated second (QEMU_CLOCK_VIRTUAL). Accepts ABORT (stops timer,
  transitions to ABORTED). DMA and countdown registers are locked.
- **DONE** (status = 0x04): Launch complete. Result register contains the
  XOR checksum. An interrupt is raised if IEN was set.
- **ABORTED** (status = 0x08): Launch was cancelled. An interrupt is raised
  if IEN was set.

DMA operation
-------------

The device uses ``pci_dma_read`` to read the payload from guest memory
at the moment the LAUNCH command is issued. The payload size is limited
to 4096 bytes.

After reading the payload, the device computes a 32-bit XOR checksum
("damage assessment"):

::

    result = 0
    for each 4-byte word in payload:
        word_val = payload[i] | (payload[i+1] << 8) |
                   (payload[i+2] << 16) | (payload[i+3] << 24)
        result ^= word_val

The guest must call ``pci_set_master`` to enable Bus Master before
issuing LAUNCH, otherwise the DMA read will return all zeros.

IRQ controller
--------------

An interrupt is generated when:
- The countdown timer expires (COMPLETE interrupt, bit 0)
- The launch is aborted during countdown (ABORTED interrupt, bit 1)
- A value is written to the IRQ raise register (for testing)

The interrupt status register reflects active interrupt sources. The
guest ISR must read this register and write the same value back to the
interrupt acknowledge register (offset 0x64) to clear the interrupt.

The device supports both INTx and MSI interrupt. By default, INTx is
used. MSI is enabled if the guest configures it through the PCI MSI
capability. Even if the driver uses only MSI, it still needs to write
to the acknowledge register to clear the interrupt status.

Timer
-----

The countdown timer uses ``QEMU_CLOCK_VIRTUAL`` and ticks every 1000
milliseconds (one simulated second per tick). The default countdown
seed is 5 seconds. The guest can change this by writing to the
countdown register (offset 0x20) before arming the device.


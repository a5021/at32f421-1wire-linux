# Host tests

Hardware-free tests for the parts of the Linux stack that can be checked
without the bench:

- `test_protocol.py` — bank-2 frame layout, CRC-16/CCITT, DS18B20
  scratchpad decoding, temperature conversion and DS18B20 channel order.
- `test_driver_contract.py` — static contracts in `kernel/at32f421_w1.c`
  (sysfs/hwmon attributes, bank-2 CRC path, cache parameters) and the
  shared decode header.
- `test_sysfs_parse.py` — `scripts/at32f421-metrics.py` and
  `web/at32w1web.py` against synthetic sysfs/hwmon trees: hwmon discovery,
  `tempN_input`/`label` units, `scratchpads` lines, map temperature
  decoding, `pio` forms and the `status` aggregator.
- `kernel/tests/test_decode.c` — the same pure helpers compiled as C and
  run by `make -C kernel host-test`.

Run them from the repository root:

```sh
python3 -m unittest discover -s tests/host -v
make -C kernel host-test
```

The helpers in `at32_ref.py` intentionally parse `protocol/at32f421_regs.h`
instead of duplicating offsets, so a register move fails the tests.

These tests do not replace the hardware-in-the-loop suite in `tests/hil/`:
probe/remove, ioctl lifetime, I2C timing and 1-Wire behaviour still need the
target board.

# Host tests

Hardware-free tests for the parts of the Linux stack that can be checked
without the bench:

- `test_protocol.py` — bank-2 frame layout, CRC-16/CCITT, DS18B20
  scratchpad decoding, temperature conversion and DS18B20 channel order.
- `test_driver_contract.py` — static contracts in `kernel/at32f421_w1.c`
  (sysfs/hwmon attributes, bank-2 CRC path, cache parameters, ioctl
  validation, open/release and remove lifetime) and the shared decode
  header.
- `test_decode_vectors.py` — `web/at32w1web.py` and `at32_ref.py` against the
  canonical CPU-independent vectors in `protocol/at32f421_vectors.json`.
- `test_sysfs_parse.py` — `scripts/at32f421-metrics.py` and
  `web/at32w1web.py` against synthetic sysfs/hwmon trees: hwmon discovery,
  `tempN_input`/`label` units, `scratchpads` lines, map temperature
  decoding, `pio` forms and the `status` aggregator.
- `kernel/tests/test_decode.c` — the same pure C helpers and vectors that
  the firmware runs (`protocol/at32f421_decode.h` and
  `protocol/at32f421_vectors.h`), built by `make -C kernel host-test`.
- `kernel/tests/test_ioctl.c` — pure ioctl validation boundaries (raw
  lengths, pull-up clamp, DS2431 block/window, DS2413 masking), also run by
  `make -C kernel host-test`.

Run them from the repository root:

```sh
python3 -m unittest discover -s tests/host -v
make -C kernel host-test
```

The helpers in `at32_ref.py` intentionally parse `protocol/at32f421_regs.h`
and the shared vectors instead of duplicating offsets, so a register move or
a CRC change fails the tests.

These tests do not replace the hardware-in-the-loop suite in `tests/hil/`:
probe/remove, ioctl lifetime, I2C timing and 1-Wire behaviour still need the
target board.

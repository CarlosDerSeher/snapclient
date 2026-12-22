# spdif_encoder: host test of the S/PDIF encoder

`components/lightsnapcast/spdif_encoder.c` turns 16 bit stereo PCM into the biphase-mark cells the
I2S peripheral shifts out. The test decodes the cells again and checks them against IEC 60958:

- the preamble of every subframe (B for frame 0 of a block of 192 frames, M, W) and the zero
  auxiliary bits,
- both samples, bit-exact, for all 65536 left values (right = ~left), with a transition at every
  cell boundary the receiver needs and the level at every preamble,
- V, U, C and P of each subframe, with P making the parity even, including the channel status
  bit C,
- the channel status block (copying permitted, 16 bit in 20, the sampling frequency code of the
  rate given to `spdif_encoder_init()`),
- the same output when the PCM is encoded in several calls (the player encodes 96 frames at a
  time), and the rejection of misaligned or odd-sized input, or too little output room.

It needs no board.

## Run

From the repository root:

```sh
gcc -std=c11 -Wall -Wextra -fsanitize=address,undefined \
    -Icomponents/lightsnapcast/include \
    test/spdif_encoder/test_spdif_encoder.c components/lightsnapcast/spdif_encoder.c \
    -o /tmp/test_spdif_encoder && /tmp/test_spdif_encoder
```

It prints nothing and exits with 0 when every check passes (it uses `assert()`).

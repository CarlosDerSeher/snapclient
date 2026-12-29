# rechunk: pcm chunks from packets of any length

Test of `components/lightsnapcast/pcm_rechunk.c` on a PC. It feeds pieces of 1 to 5760 frames and checks
each chunk's samples and timestamp, also after a gap, a jump of the timeline and without a free chunk.

```sh
gcc -Wall -Wextra -g -fsanitize=address,undefined -Itest/rechunk/stub \
    -Icomponents/lightsnapcast/include test/rechunk/host_test.c \
    components/lightsnapcast/pcm_rechunk.c -o /tmp/rechunk
/tmp/rechunk
```

It ends with `all tests passed`.

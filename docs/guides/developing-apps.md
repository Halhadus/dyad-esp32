# Developing Applications

Dyad userspace executables are statically linked, freestanding ELF32 (`EM_XTENSA`) binaries stored in LittleFS under `/bin/`.

## Building Existing Examples

```sh
make -C sdk all
```

Outputs are placed in `build/apps/*.elf` and automatically packaged into `build/rootfs.bin` by `make image`.

## Creating a Minimal App

Include `<dyad/app.h>` and define `main(int argc, char **argv)`:

```c
#include <dyad/app.h>

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char msg[] = "hello from dyad userspace\n";
    dyad_write(1, msg, sizeof(msg) - 1);
    return 0;
}
```

Link against `libdyad.a` and `crt0.o` using `sdk/Makefile` rules (see [SDK Reference](../reference/sdk.md)).

## Uploading & Running Without Reflashing

Using `dyadctl` over UART0 or USB Serial/JTAG:

```sh
./dyad ctl --port /dev/ttyACM0 put build/apps/my_app.elf /bin/my_app.elf
```

Then execute inside `dyadsh`:

```text
run /bin/my_app.elf
```

## Signing Applications

For protected execution backed by a delegated app-signing certificate:

```sh
./dyad cert --help
./dyad sign-app --help
```

See [Secure Boot & Flash Encryption](../reference/secure-boot.md) for root trust details.

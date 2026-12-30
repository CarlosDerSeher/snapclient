
# Building in Docker

### Prerequisities
- Linux platform
- Docker
- Repository clone (refer to [README.md](../README.md))

No need to install ESP-IDF or anything else. All commands should be run in project root folder.

The commands below run the container as your own user (`--user`), so files created in the
project (`build/`, `sdkconfig`, ...) belong to you and not to root. `-e HOME=/tmp` gives the
tools in the container a writable home directory.
If you used the old root-based commands before, give the files back to your user once:
```
sudo chown -R $USER: build sdkconfig
```

## VS Code and Docker

### VS Code tasks

[.vscode/tasks.json](../.vscode/tasks.json) provides disposable Docker tasks:

- **Start Docker Container for Build** starts an interactive shell in the ESP-IDF container
  with serial access for flashing and monitoring when the device is available.
- **Apply Board Defaults (Docker)** asks for the chip, then lists available defaults files
  in the terminal. Enter their numbers in the order to apply them; no files are selected
  automatically. Select `sdkconfig.defaults` first, PSRAM next if needed, the board file,
  and optional overlays afterward. Enter `q` to cancel. Target-specific companion defaults
  are loaded automatically by ESP-IDF and are not listed. The task runs `set-target`, which
  recreates `sdkconfig` and preserves the old configuration as `sdkconfig.old`. Use it
  initially and when switching boards; see [board defaults](configuration.md#start-from-your-boards-defaults)
  for details.
- **Menuconfig (Docker)** opens the configuration menu.
- **Build (Docker)** builds without flashing or requiring a serial device.
- **Build, Flash and Monitor (Docker)** is the default build task. It builds the project,
  flashes at 1,000,000 baud, and starts the serial monitor.

Run a task with **Terminal > Run Task** or run the default build task with **Terminal > Run
Build Task**. All tasks mount the workspace at its host path, matching the commands below so
they can share the same build directory. The containers are removed on exit. If an existing build was
created using the old documentation's `/project` mount, run `idf.py fullclean` in a container
using the new mount before rebuilding.

The interactive Build container and the Build, Flash and Monitor task set `ESPPORT` for
`idf.py` and use `ESPPORT` from VS Code's environment, or `/dev/ttyUSB0` if it is unset or
empty. The interactive Build container starts without serial access if the device is
unavailable; the Build, Flash and Monitor task requires it. Connect the device before starting
the Build container if you intend to flash or monitor from its shell. To use another port
without a prompt, start VS Code with it exported:

```
export ESPPORT=/dev/ttyACM0
code .
```

An already running VS Code instance may need to be restarted to inherit the new value.

These tasks require Docker and VS Code to run on the host. They are useful for one-off builds
or a build-flash-monitor cycle without keeping a container open.

### Serial port access
Only the serial port of the board is passed into the container (`--device`), no `--privileged`
mode is needed. Adjust `/dev/ttyUSB0` if your board shows up under a different name, e.g.
`/dev/ttyACM0` for boards with native USB (ESP32-S3). The device must be plugged in when the
container starts.

Serial ports belong to a group (`dialout` on most distributions, `uucp` on Arch Linux). The
container gets the port's group with `--group-add $(stat -c %g /dev/ttyUSB0)`, which works with any
group name.
To use the port outside of docker as well (e.g. `esptool` or the RFC2217 server below), add your
user to that group once and log out and in again:
```
sudo usermod -aG dialout $USER
```
On Arch Linux use `uucp` instead of `dialout`.

## Configure, Build and Flash
### Start an interactive IDF environnement
In this interactive shell you can run menuconfig, build, flash and monitor command.
```
docker run --rm -it --user $(id -u):$(id -g) --group-add $(stat -c %g /dev/ttyUSB0) --device /dev/ttyUSB0 -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5
```

### Configure
Then in your docker interactive shell, start from your board's defaults (here the LyraT 4.3; see
[Start from your board's defaults](configuration.md#start-from-your-boards-defaults) for the list
and the order of the files):
```
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults_psram;sdkconfig.defaults.espressif-lyra-t-43" set-target esp32
```
Then customize what you need on top (Wi-Fi, server, DSP, pins). More info about the options in
[configuration.md](configuration.md#customize-with-menuconfig).
```
idf.py menuconfig
```
Save with `<s>` and exit with `<q>`.

### Build, flash and monitor:
```
idf.py build flash monitor
```
Flashing is faster with a higher baud rate, e.g. `idf.py -b 1000000 flash monitor`.

### Exit
Exit IDF monitor mode: `<Ctrl+]>`

Exit docker interactive shell: `exit`

## Specific actions
If you want to execute a specific command or to generate a reusable .bin file.
### Apply a board's defaults
```
docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5 idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults_psram;sdkconfig.defaults.espressif-lyra-t-43" set-target esp32
```

### menuconfig
```
docker run --rm -it --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5 idf.py menuconfig
```

### Build
```
docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5 idf.py build
```

### Flash
```
docker run --rm -it --user $(id -u):$(id -g) --group-add $(stat -c %g /dev/ttyUSB0) --device /dev/ttyUSB0 -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5 idf.py -p /dev/ttyUSB0 -b 1000000 flash monitor
```

Mapping of serial port to container is not simple in windows but you can merge all generated `bin` files into single firmware and flash the firmware manually using some windows tool.
 - [ESP Tool web flasher](https://espressif.github.io/esptool-js/)
 - [ESP32 Flash Download tool](https://www.espressif.com/en/support/download/other-tools)

On MacOS / Linux  you need to install a small python package, make sure that pip is installed on your machine:

```
pip install esptool
```
After installation you can start the SerialServer with this command:
```
esp_rfc2217_server.py -v -p 4000 dev/serialDevice
```

Create now a new terminal run the docker container and flash it using this command:
```
idf.py --port 'rfc2217://host.docker.internal:4000?ign_set_control' flash monitor
```

#### Merge bins into single firmware bin file
```
docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:$PWD" -w "$PWD" espressif/idf:v5.5.5 idf.py merged-bin
```

Write the file `build/snapclient-<version>-<chip>-<board name>.bin` to the chip at address 0x0
(addresses, flash settings and chip come from the build). This erases the settings saved on the
board. For a file name of your choice use `idf.py merge-bin -o firmware.bin`.
The second file, `...-ota.bin`, is for OTA updates in the web interface.




--------------------
### More details
```
docker run
    --rm                            // Removes container after exit
    -it                             // runs interactive terminal
    --user $(id -u):$(id -g)        // runs as your user, so created files belong to you
    --group-add <gid of the port>   // grants access to the serial port ($(stat -c %g /dev/ttyUSB0))
    --device /dev/ttyUSB0           // passes the board's serial port into the container
    -e HOME=/tmp                    // writable home directory for the tools
    -v "$PWD:$PWD"                  // mounts the current directory at the same path in the container
    -w "$PWD"                       // sets the container working directory to that path
    espressif/idf:v5.5.5            // image name + version
    idf.py menuconfig               // run menuconfig
```

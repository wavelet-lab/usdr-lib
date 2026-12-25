# usdr-lib

uSDR software libraries, driver and utilities

## Installation from packages

### Ubuntu 20.04, 22.04, 24.04, 26.04

#### Add the repository

```shell
sudo add-apt-repository ppa:wavelet-lab/usdr-lib
sudo apt update
```

#### Install the tools

```shell
sudo apt install usdr-tools
```

#### SoapySDR plugin

```shell
sudo apt install soapysdr-module-usdr
```

#### PCIe driver

```shell
sudo apt install usdr-dkms
sudo modprobe usdr_pcie_uram
```

#### Install the development package

```shell
sudo apt install libusdr-dev
```

### Ubuntu 18.04, Debian 12 (or any supported release without the PPA)

#### Download

Go to the [releases page](https://github.com/wavelet-lab/usdr-lib/releases) and download the archive for your distribution and architecture:

`usdr-lib-<version>-<distribution>-<architecture>.tar`

* distribution: `ubuntu-bionic` (18.04), `ubuntu-focal` (20.04), `ubuntu-jammy` (22.04), `ubuntu-noble` (24.04), `ubuntu-resolute` (26.04), `debian-bookworm` (12)
* architecture: `amd64` or `aarch64`

For example, Debian 12 on x86-64: `usdr-lib-1.0.1-debian-bookworm-amd64.tar`.

Check and unpack the archive:

```shell
sha256sum -c usdr-lib-*.tar.sha256
mkdir usdr-lib && tar -xf usdr-lib-*.tar -C usdr-lib
cd usdr-lib
```

#### Install packages

`apt` installs the dependencies of the local packages itself:

```shell
sudo apt install ./*.deb
```

Install only the packages you need (see the list above): `libusdr` is always required.

### Device access

The packages install udev rules that let non-root users open uSDR devices
(`/etc/udev/rules.d/50-usdr-usb.rules` for USB, `50-usdr-pcie-driver.rules` for PCIe).
Re-plug a USB device after installing them.

### Quick check

```shell
usdr_dm_create -h                      # tool options
SoapySDRUtil --find="driver=usdr"      # needs soapysdr-module-usdr
```

## Build from source

#### Clone the repository

```shell
git clone https://github.com/wavelet-lab/usdr-lib.git
cd usdr-lib
```

#### Dependencies

##### Ubuntu 18.04

```shell
sudo apt install build-essential gcc-8 g++-8 dwarves -y
sudo apt install libusb-1.0-0-dev libsoapysdr-dev check dkms curl -y

# Packages for 18.04 are built with GCC 8
sudo update-alternatives --install /usr/bin/gcc gcc /usr/bin/gcc-8 80
sudo update-alternatives --install /usr/bin/g++ g++ /usr/bin/g++-8 80

# Install fresh version of Cmake
sudo apt install libssl-dev -y
curl -fsSL https://github.com/Kitware/CMake/releases/download/v3.28.3/cmake-3.28.3.tar.gz -o cmake-3.28.3.tar.gz
tar xzf cmake-3.28.3.tar.gz
cd cmake-3.28.3
./bootstrap
make
sudo make install
sudo update-alternatives --install /usr/bin/cmake cmake /usr/local/bin/cmake 10
cd ..

# Install Python3.8
sudo apt install python3.8 python3.8-distutils -y
sudo update-alternatives --install /usr/bin/python3 python3 /usr/bin/python3.8 10
curl -fsSL https://bootstrap.pypa.io/pip/3.8/get-pip.py | sudo python3.8
sudo python3.8 -m pip install pyyaml
```

On 18.04 the AVX-512 code is disabled: add `-DENABLE_AVX512=OFF` to the `cmake` command below.

##### Ubuntu 20.04, 22.04, 24.04, 26.04, Debian 12

```shell
sudo apt install build-essential cmake python3 python3-venv python3-yaml dwarves -y
sudo apt install libusb-1.0-0-dev libsoapysdr-dev check dkms -y
```

#### Build

```shell
mkdir build
cd build
cmake ../src
make -j$(nproc)
```

`cmake` stops if SoapySDR is not found; pass `-DENABLE_SOAPY=OFF` to build without the SoapySDR plugin.
Other options: `-DCMAKE_INSTALL_PREFIX=<path>` (default `/usr/local`), `-DENABLE_TESTS=ON`, `-DENABLE_AVX512=OFF`.

#### Install

```shell
sudo make install
sudo ldconfig
```

To use USB devices without root, install the udev rule:

```shell
sudo cp ../src/lib/device/50-usdr-usb.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
```

#### Build kernel module

```shell
sudo apt install linux-headers-$(uname -r)
cd ../src/lib/lowlevel/pcie_uram/driver
make
sudo insmod usdr_pcie_uram.ko
sudo cp helpers/50-usdr-pcie-driver.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
```

The module loaded with `insmod` is gone after a reboot; for a permanent install use the `usdr-dkms` package.

### Building packages

Builds the Debian packages for the selected distributions and architectures in Docker containers.
Needs Docker, [Go Task](https://taskfile.dev/installation/) (`task`) and `whiptail`:

```shell
sudo apt install whiptail
task packages
```

The resulting packages are saved under `output/<distribution>-<architecture>/`.
Build logs are saved under `output/logs/`.

## Finding the installed `usdr` library

You can find and use the installed library in two common ways — with `pkg-config` or with CMake's `find_package`.

- Using pkg-config

```bash
# set to the install prefix used during `make install`
export INSTALL_PREFIX=/path/to/install
export PKG_CONFIG_PATH="$INSTALL_PREFIX/lib/pkgconfig:$PKG_CONFIG_PATH"

# Get version, cflags and libs
pkg-config --modversion usdr
pkg-config --cflags usdr   # include flags, e.g. -I/path/to/install/include
pkg-config --libs usdr     # link flags, e.g. -L/path/to/install/lib -lusdr
```

- Using CMake `find_package` (CONFIG-mode)

Create a small CMake project that uses the installed package (replace `/path/to/install` with your install prefix):

```cmake
cmake_minimum_required(VERSION 3.8)
project(example C)
find_package(usdr CONFIG REQUIRED)
add_executable(example main.c)
target_link_libraries(example PRIVATE usdr::usdr)
```

Then configure and build:

```bash
mkdir build && cd build
cmake -DCMAKE_PREFIX_PATH=/path/to/install ..
cmake --build .
```

If `find_package` fails, ensure the file `usdrConfig.cmake` is installed under `<install-prefix>/lib/cmake/usdr/` (or the corresponding `libdir/cmake/usdr` for your system) and pass that prefix via `CMAKE_PREFIX_PATH`.

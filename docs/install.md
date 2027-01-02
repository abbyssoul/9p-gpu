# Install and Use

This exports the GPU of one computer, here `gpuhost`, and runs a kernel on it from another one.

**Before you begin:** whoever is let in can run any code on the GPU, and drivers of GPUs were not made to resist attacks. So let in only
whom you trust with that computer. See [what confines a worker](architecture.md#36-confinement), and what does not.

| | The computer with the GPU | Those that use it |
| --- | --- | --- |
| Package | `9p-gpu` | `9p-gpu-opencl` for programs, `9p-gpu-client` for files |
| System | Debian 12, Ubuntu 22.04, or newer, on x86_64 or arm64 | The same |
| Linux | 5.13 or newer, better 6.12, for [confinement](architecture.md#36-confinement) | Any for `9p-gpu-opencl`. For files **6.17 or 7.0** were tested. With 6.8, the original one of Ubuntu 24.04, files seem to be empty. `linux-generic-hwe-24.04` has a newer one |
| Driver | One for OpenCL: ROCm for AMD, or that of NVIDIA. `clinfo -l` has to list the GPU | None |

## On the computer with the GPU

Download `9p-gpu_…_amd64.deb` from the [releases](https://github.com/abbyssoul/9p-gpu/releases), or that for `arm64`, and install it:

```shell
sudo apt install ./9p-gpu_*.deb
```

Make a key for the server, with all names and addresses that clients will use for it. Then one for each client:

```shell
sudo 9p-gpu-keys server gpuhost.local 10.1.2.3
```

```shell
sudo 9p-gpu-keys client laptop
```

The second command makes the directory `9p-gpu-laptop`, with all that the client needs. Move it there in a way that nobody else can read,
such as `scp -r`, and delete it here.

Look at the settings in `/etc/9p-gpu/9p-gpud.conf`. They export the first GPU as `gpu0`. **Set `vram-mib`** if anything else uses the GPU, and
for AMD in any case: when its memory is full, their driver uses that of the computer, and nobody gets an error. Then check, and start:

```shell
sudo -u gpu9p 9p-gpud --check
```

```shell
sudo systemctl enable --now 9p-gpud
```

If there is a firewall, allow port 5641 for TCP. The log is in `journalctl -u 9p-gpud`.

## On the other computer: programs for OpenCL

They need no changes. Install the driver:

```shell
sudo apt install ./9p-gpu-opencl_*.deb
```

Put the directory from above to `~/.config/9p-gpu`, and name the GPU in `client.conf` beside it. This needs no root, and no mount:

```shell
mkdir -p ~/.config/9p-gpu && mv 9p-gpu-laptop ~/.config/9p-gpu/ && echo "gpu: tls:gpuhost.local gpu0 9p-gpu-laptop" > ~/.config/9p-gpu/client.conf
```

`clinfo -l` then lists the GPU under the platform `9p-gpu`, beside those of this computer:

```shell
clinfo -l
```

It is OpenCL 1.2 without images. [client.conf(5)](../man/9p-gpu-client.conf.5) has the limits. If the GPU is missing, `NINEPGPU_DEBUG=1 clinfo -l` says why.

## On the other computer: files

```shell
sudo apt install ./9p-gpu-client_*.deb
```

In the directory from above, mount the GPU. Only the user in `access=` can use it then, and `access=any` lets in everybody on this computer:

```shell
sudo mkdir -p /mnt/gpu0 && sudo mount -t 9ps gpuhost.local:/gpu0 /mnt/gpu0 -o port=5641,cert=$PWD/client.crt,key=$PWD/client.key,ca=$PWD/server-ca.crt,access=$(id -u)
```

```shell
cat /mnt/gpu0/info
```

Run a kernel. The examples compare what the GPU says with the processor:

```shell
/usr/share/9p-gpu-client/examples/vec_add.sh /mnt/gpu0
```

```shell
/usr/share/9p-gpu-client/examples/sgemm.py /mnt/gpu0
```

Many kernels at once, which the GPU runs without a round trip for each:

```shell
/usr/share/9p-gpu-client/examples/batch.py /mnt/gpu0 1000
```

`sgemm.cpp` beside them does the same in C++. They are short, and show how to use the files. The [walkthrough](filesystem-spec.md#5-end-to-end-shell-walkthrough) does it step by step, and the
[specification](filesystem-spec.md) has all files and commands.

## When something is wrong

- **`mount` fails:** repeat it as `mount.9ps …` with `-f` at the end. This needs no root, mounts nothing, and says why. The server's log says more.
- **"certificate is for other names":** the client used a name that is not in the server's key. `9p-gpu-keys server <all names>` makes a new one,
  and clients need nothing new.
- **`/mnt/gpu0/info` is empty:** the kernel of the client is too old, see above.
- **`9p-gpud --check` finds no device:** `sudo -u gpu9p clinfo -l` shows what this account sees. It has to be in the group of `/dev/dri/renderD*` and `/dev/kfd`,
  mostly `render`. For NVIDIA, `/dev/nvidia-uvm` has to exist: the service makes it with `nvidia-modprobe`.
- **A kernel or build fails:** `cat /mnt/gpu0/ctx/<number>/status` and `…/prog/<number>/log`, while the context is still open.
- **A driver needs files that workers may not use:** `worker-confinement: no` shows whether it is that. Then please open an issue.
- **After a restart of the server,** or when the network was gone for long: `sudo umount /mnt/gpu0`, and mount again. Contexts are lost.

## Later

- **Who is let in:** `sudo 9p-gpu-keys list`, and `sudo 9p-gpu-keys remove laptop` ends the connections of that client.
- **Updates** do not restart the service, as that ends all contexts: `sudo systemctl restart 9p-gpud` does it when it suits.
- **`/etc/fstab`,** on one line: `gpuhost.local:/gpu0 /mnt/gpu0 9ps _netdev,nofail,port=5641,cert=…,key=…,ca=…,access=1000 0 0`.
- **To remove it:** `sudo apt purge 9p-gpu`. Settings and keys stay in `/etc/9p-gpu`.

Manual pages: `9p-gpud(8)`, `9p-gpud.conf(5)`, `9p-gpu-keys(8)`, `9p-gpu-client.conf(5)`, and `mount.9ps(8)`.

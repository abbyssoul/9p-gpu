**Experimental.** Whoever is let in can run any code on the GPU, and nobody but the author has reviewed the security yet. So let in
only whom you trust with that computer. Please [report vulnerabilities](https://github.com/abbyssoul/9p-gpu/blob/main/SECURITY.md)
in private.

Packages for Debian 12, Ubuntu 22.04, and newer ones, on x86_64 (`amd64`) and arm64:

- **`9p-gpu`**, for the computer with the GPU. It needs an OpenCL driver, such as that of ROCm or NVIDIA.
- **`9p-gpu-opencl`**, for those that use it: a driver, with which programs for OpenCL see that GPU as if it was theirs.
- **`9p-gpu-client`**, for those that want it as files. It needs Linux 6.17 or newer: that of Ubuntu 24.04, 6.8, can not
  read these files. Versions between them were not tested.

[How to install and use them](https://github.com/abbyssoul/9p-gpu/blob/main/docs/install.md). `SHA256SUMS` has the checksums, and
`gh attestation verify <file> --repo abbyssoul/9p-gpu` proves where a file was built.

# UniXNU toolchain (clang with the XNU patch, ld64, mig) to build the kernel without Xcode.
ARG REGISTRY=docker.io
FROM ${REGISTRY}/library/ubuntu:26.04
ARG UNIXNU_COMMIT=ccd2dc1
ARG JOBS=8
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates git python3 python3-pip python3-venv sudo
RUN git clone https://github.com/UniXNU/UniXNU /opt/unixnu-src && git -C /opt/unixnu-src checkout -q "$UNIXNU_COMMIT"
# The fourth __ptrauth argument (authenticates-null-values) is needed for the arm64e ABI.
COPY llvm-ptrauth-options.patch iig-ptrauth-cast.patch /tmp/
RUN cd /opt/unixnu-src/scripts/linux && cat /tmp/llvm-ptrauth-options.patch >> llvm-xnu-builtin-type.patch && \
 cat /tmp/iig-ptrauth-cast.patch >> iig-port-darwin-target.patch
RUN cd /opt/unixnu-src && python3 scripts/linux/setup-toolchain.py -j "$JOBS"
WORKDIR /work
# NULL is signed by every kind of store and initialization (as Apple clang does), a plain __ptrauth stores zero.
COPY ptrauth-null.c /tmp/
RUN set -e; /opt/unixnu-linux/llvm/bin/clang -target arm64e-apple-ios27.0 -O2 -S -o /tmp/t.s /tmp/ptrauth-null.c; \
 signs() { sed -n "/^_$1:/,/cfi_endproc/p" /tmp/t.s | grep -q pacda; }; \
 for f in z li null ze zem zb; do signs $f || { echo "$f: NULL is not signed"; exit 1; }; done; \
 if signs plain; then echo "plain: unexpected signature"; exit 1; fi
# What the installer needs besides the toolchain: APFS and FAT formatting, boot entries, decryption of the IPSW volumes.
ARG IPSW_VERSION=3.1.763
RUN apt-get install -y --no-install-recommends apfsprogs dosfstools efibootmgr zstd curl && apt-get clean && rm -rf /var/lib/apt/lists/* /tmp/* /var/tmp/* && \
 case $(uname -m) in aarch64) a=arm64 ;; *) a=x86_64 ;; esac && \
 curl -fsSL "https://github.com/blacktop/ipsw/releases/download/v$IPSW_VERSION/ipsw_${IPSW_VERSION}_linux_$a.tar.gz" | tar xz -C /usr/local/bin ipsw

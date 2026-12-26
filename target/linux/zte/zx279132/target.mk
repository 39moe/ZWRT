ARCH:=aarch64
SUBTARGET:=zx279132
BOARDNAME:=ZX279132 based boards
CPU_TYPE:=cortex-a53
KERNELNAME:=Image dtbs

# ZX279132 independent subtarget sharing the unified V2-SlotA NPU driver
# (`kmod-zte-npu-native` + `zte-npu-native-firmware` zx279132/{nnp,nnp-eth}.bin)
# and 7 userspace packages, with ZX279132-specific CPUFreq & fit-64bit isolation.
DEFAULT_PACKAGES += \
	kmod-zte-npu-native \
	kmod-tun \
	zte-core \
	zte-client-limits \
	zte-wan-ports \
	kmod-nf-flow \
	kmod-nft-offload \
	kmod-nft-compat \
	kmod-ipt-core \
	kmod-ipt-conntrack \
	kmod-ipt-conntrack-extra \
	kmod-ipt-ipopt \
	kmod-ipt-ipset \
	kmod-nf-nat6 \
	kmod-ip6-tunnel \
	kmod-sit \
	kmod-ipip \
	kmod-gre \
	kmod-gre6 \
	kmod-wireguard \
	kmod-vxlan \
	ds-lite \
	6in4 \
	6rd \
	gre \
	wireguard-tools \
	luci-proto-ipv6 \
	luci-proto-wireguard \
	luci-proto-gre \
	ethtool \
	kmod-inet-diag \
	kmod-tcp-bbr \
	kmod-ipsec \
	kmod-ipsec4 \
	kmod-ipsec6 \
	kmod-xfrm-interface \
	kmod-nft-xfrm \
	xfrm \
	luci-proto-xfrm \
	kmod-tls \
	kmod-dm \
	kmod-crypto-essiv \
	kmod-macsec \
	kmod-crypto-aead \
	kmod-crypto-authenc \
	kmod-crypto-cbc \
	kmod-crypto-ccm \
	kmod-crypto-cmac \
	kmod-crypto-ctr \
	kmod-crypto-des \
	kmod-crypto-ecb \
	kmod-crypto-echainiv \
	kmod-crypto-gcm \
	kmod-crypto-hmac \
	kmod-crypto-md5 \
	kmod-crypto-seqiv \
	kmod-crypto-sha1 \
	kmod-crypto-sha256 \
	kmod-crypto-sha512 \
	kmod-crypto-user \
	zx-sec-ctl \
	libopenssl-conf \
	libopenssl-devcrypto \
	openssl-util \
	autocore \
	cpufreq \
	luci-app-cpufreq \
	luci-i18n-cpufreq-zh-cn

define Target/Description
	Build squashfs firmware and initramfs fit-64bit images for the ZTE ZX279132 SoC family
	with unified V2-SlotA NPU offload, BTTL SEC/TRNG hardware crypto, and ZX279132 CPUFreq.
endef

#
# wpa_supplicant (hostap 2.12) for ReactOS
#
# WPA/WPA2 supplicant running in user mode. It talks to the wireless miniport
# through NDISUIO (NDIS 5.1 OID_802_11_* requests, EAPOL frames) and uses the
# internal crypto and TLS implementation, so no OpenSSL or WinPcap is needed.
#
# The source lists match the upstream Makefile with this configuration:
#   CONFIG_NATIVE_WINDOWS=y  CONFIG_OS=win32  CONFIG_ELOOP=eloop_win
#   CONFIG_DRIVER_NDIS=y  CONFIG_USE_NDISUIO=y  CONFIG_L2_PACKET=ndis
#   CONFIG_CTRL_IFACE=named_pipe  CONFIG_BACKEND=file
#   CONFIG_TLS=internal  CONFIG_INTERNAL_LIBTOMMATH=y  CONFIG_NO_RANDOM_POOL=y
#   CONFIG_IEEE8021X_EAPOL=y  CONFIG_PKCS12=y
#   CONFIG_EAP_MD5/MSCHAPV2/TLS/PEAP/TTLS/GTC=y
# CONFIG_NDIS_EVENTS_INTEGRATED is not used, it needs WMI; driver_ndis polls
# the BSSID instead to detect connect and disconnect.
#

set(WPAS_SRC ${CMAKE_CURRENT_SOURCE_DIR}/wpa_supplicant)
set(WPAS_LIB ${CMAKE_CURRENT_SOURCE_DIR}/src)

include_directories(
    ${WPAS_SRC}
    ${WPAS_LIB}
    ${WPAS_LIB}/utils)

# defines shared by all programs
set(WPAS_DEFINITIONS
    CONFIG_NATIVE_WINDOWS
    CONFIG_CTRL_IFACE
    CONFIG_CTRL_IFACE_NAMED_PIPE
    CONFIG_NO_RANDOM_POOL
    CONFIG_CRYPTO_INTERNAL
    CONFIG_SHA256
    CONFIG_INTERNAL_SHA384
    CONFIG_INTERNAL_SHA512
    # getopt and other helpers the CRT does not have (src/utils/common.c)
    CONFIG_ANSI_C_EXTRA
    # socklen_t comes from ws2tcpip.h
    CONFIG_NO_SOCKLEN_T_TYPEDEF
    # keep the compiler's __func__, CONFIG_ANSI_C_EXTRA would replace it by a string
    __func__=__func__
    _CRT_SECURE_NO_WARNINGS)

# third party code, warnings which are harmless here would stop the build
if(MSVC)
    add_compile_options(
        /wd4267  # conversion from size_t to a smaller type
        /wd4996  # POSIX names and CRT functions declared deprecated
        /wd4146  # unary minus applied to an unsigned type
        /wd4334  # 32 bit shift converted to 64 bit
        /wd4090) # different const qualifiers
else()
    add_compile_options(
        -Wno-unused-function
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        -Wno-sign-compare
        -Wno-maybe-uninitialized
        -Wno-attributes) # snprintf is redeclared without dllimport
endif()

#
# wpa_supplicant.exe
#
list(APPEND WPA_SUPPLICANT_SOURCE
    # wpa_supplicant core
    ${WPAS_SRC}/bss.c
    ${WPAS_SRC}/bssid_ignore.c
    ${WPAS_SRC}/config.c
    ${WPAS_SRC}/config_file.c
    ${WPAS_SRC}/ctrl_iface.c
    ${WPAS_SRC}/ctrl_iface_named_pipe.c
    ${WPAS_SRC}/eap_register.c
    ${WPAS_SRC}/events.c
    ${WPAS_SRC}/main.c
    ${WPAS_SRC}/notify.c
    ${WPAS_SRC}/op_classes.c
    ${WPAS_SRC}/robust_av.c
    ${WPAS_SRC}/rrm.c
    ${WPAS_SRC}/scan.c
    ${WPAS_SRC}/twt.c
    ${WPAS_SRC}/wmm_ac.c
    ${WPAS_SRC}/wpa_supplicant.c
    ${WPAS_SRC}/wpas_glue.c
    # common
    ${WPAS_LIB}/common/hw_features_common.c
    ${WPAS_LIB}/common/ieee802_11_common.c
    ${WPAS_LIB}/common/ptksa_cache.c
    ${WPAS_LIB}/common/wpa_common.c
    # crypto, internal implementation
    ${WPAS_LIB}/crypto/aes-internal.c
    ${WPAS_LIB}/crypto/aes-internal-dec.c
    ${WPAS_LIB}/crypto/aes-internal-enc.c
    ${WPAS_LIB}/crypto/aes-omac1.c
    ${WPAS_LIB}/crypto/aes-unwrap.c
    ${WPAS_LIB}/crypto/crypto_internal.c
    ${WPAS_LIB}/crypto/crypto_internal-cipher.c
    ${WPAS_LIB}/crypto/crypto_internal-modexp.c
    ${WPAS_LIB}/crypto/crypto_internal-rsa.c
    ${WPAS_LIB}/crypto/des-internal.c
    ${WPAS_LIB}/crypto/md4-internal.c
    ${WPAS_LIB}/crypto/md5.c
    ${WPAS_LIB}/crypto/md5-internal.c
    ${WPAS_LIB}/crypto/ms_funcs.c
    ${WPAS_LIB}/crypto/rc4.c
    ${WPAS_LIB}/crypto/sha1.c
    ${WPAS_LIB}/crypto/sha1-internal.c
    ${WPAS_LIB}/crypto/sha1-pbkdf2.c
    ${WPAS_LIB}/crypto/sha1-prf.c
    ${WPAS_LIB}/crypto/sha1-tlsprf.c
    ${WPAS_LIB}/crypto/sha256.c
    ${WPAS_LIB}/crypto/sha256-internal.c
    ${WPAS_LIB}/crypto/sha256-prf.c
    ${WPAS_LIB}/crypto/sha384-internal.c
    ${WPAS_LIB}/crypto/sha512-internal.c
    ${WPAS_LIB}/crypto/tls_internal.c
    # driver interface: NDIS 5.1 through NDISUIO
    ${WPAS_LIB}/drivers/driver_common.c
    ${WPAS_LIB}/drivers/driver_ndis.c
    ${WPAS_LIB}/drivers/drivers.c
    ${WPAS_LIB}/l2_packet/l2_packet_ndis.c
    # EAP peer methods
    ${WPAS_LIB}/eap_common/chap.c
    ${WPAS_LIB}/eap_common/eap_common.c
    ${WPAS_LIB}/eap_common/eap_peap_common.c
    ${WPAS_LIB}/eap_peer/eap.c
    ${WPAS_LIB}/eap_peer/eap_gtc.c
    ${WPAS_LIB}/eap_peer/eap_md5.c
    ${WPAS_LIB}/eap_peer/eap_methods.c
    ${WPAS_LIB}/eap_peer/eap_mschapv2.c
    ${WPAS_LIB}/eap_peer/eap_peap.c
    ${WPAS_LIB}/eap_peer/eap_tls.c
    ${WPAS_LIB}/eap_peer/eap_tls_common.c
    ${WPAS_LIB}/eap_peer/eap_ttls.c
    ${WPAS_LIB}/eap_peer/mschapv2.c
    ${WPAS_LIB}/eapol_supp/eapol_supp_sm.c
    # RSN (WPA/WPA2) supplicant
    ${WPAS_LIB}/rsn_supp/pmksa_cache.c
    ${WPAS_LIB}/rsn_supp/preauth.c
    ${WPAS_LIB}/rsn_supp/wpa.c
    ${WPAS_LIB}/rsn_supp/wpa_ie.c
    # internal TLS client
    ${WPAS_LIB}/tls/asn1.c
    ${WPAS_LIB}/tls/bignum.c
    ${WPAS_LIB}/tls/pkcs1.c
    ${WPAS_LIB}/tls/pkcs5.c
    ${WPAS_LIB}/tls/pkcs8.c
    ${WPAS_LIB}/tls/rsa.c
    ${WPAS_LIB}/tls/tlsv1_client.c
    ${WPAS_LIB}/tls/tlsv1_client_ocsp.c
    ${WPAS_LIB}/tls/tlsv1_client_read.c
    ${WPAS_LIB}/tls/tlsv1_client_write.c
    ${WPAS_LIB}/tls/tlsv1_common.c
    ${WPAS_LIB}/tls/tlsv1_cred.c
    ${WPAS_LIB}/tls/tlsv1_record.c
    ${WPAS_LIB}/tls/x509v3.c
    # utilities
    ${WPAS_LIB}/utils/base64.c
    ${WPAS_LIB}/utils/bitfield.c
    ${WPAS_LIB}/utils/common.c
    ${WPAS_LIB}/utils/config.c
    ${WPAS_LIB}/utils/crc32.c
    ${WPAS_LIB}/utils/eloop_win.c
    ${WPAS_LIB}/utils/ip_addr.c
    ${WPAS_LIB}/utils/os_win32.c
    ${WPAS_LIB}/utils/wpa_debug.c
    ${WPAS_LIB}/utils/wpabuf.c)

add_executable(wpa_supplicant ${WPA_SUPPLICANT_SOURCE})
set_module_type(wpa_supplicant win32cui)
target_compile_definitions(wpa_supplicant PRIVATE
    ${WPAS_DEFINITIONS}
    CONFIG_BACKEND_FILE
    CONFIG_DRIVER_NDIS
    CONFIG_USE_NDISUIO
    IEEE8021X_EAPOL
    PKCS12_FUNCS
    EAP_MD5
    EAP_MSCHAPv2
    EAP_TLS
    EAP_PEAP
    EAP_TTLS
    EAP_GTC
    CONFIG_TLS_INTERNAL_CLIENT
    CONFIG_INTERNAL_LIBTOMMATH
    CONFIG_DES)
add_importlibs(wpa_supplicant ws2_32 advapi32 msvcrt kernel32)
add_cd_file(TARGET wpa_supplicant DESTINATION reactos/system32 FOR all)

#
# wpa_cli.exe, control utility, connects to the named pipe of wpa_supplicant
#
list(APPEND WPA_CLI_SOURCE
    ${WPAS_SRC}/wpa_cli.c
    ${WPAS_LIB}/common/cli.c
    ${WPAS_LIB}/common/wpa_ctrl.c
    ${WPAS_LIB}/utils/common.c
    ${WPAS_LIB}/utils/edit_simple.c
    ${WPAS_LIB}/utils/eloop_win.c
    ${WPAS_LIB}/utils/os_win32.c
    ${WPAS_LIB}/utils/wpa_debug.c)

add_executable(wpa_cli ${WPA_CLI_SOURCE})
set_module_type(wpa_cli win32cui)
target_compile_definitions(wpa_cli PRIVATE ${WPAS_DEFINITIONS})
add_importlibs(wpa_cli ws2_32 advapi32 msvcrt kernel32)
add_cd_file(TARGET wpa_cli DESTINATION reactos/system32 FOR all)

#
# wpa_passphrase.exe, computes the PSK of a passphrase and SSID
#
list(APPEND WPA_PASSPHRASE_SOURCE
    ${WPAS_SRC}/wpa_passphrase.c
    ${WPAS_LIB}/crypto/crypto_internal.c
    ${WPAS_LIB}/crypto/md5.c
    ${WPAS_LIB}/crypto/md5-internal.c
    ${WPAS_LIB}/crypto/sha1.c
    ${WPAS_LIB}/crypto/sha1-internal.c
    ${WPAS_LIB}/crypto/sha1-pbkdf2.c
    ${WPAS_LIB}/crypto/sha1-prf.c
    ${WPAS_LIB}/crypto/sha1-tlsprf.c
    ${WPAS_LIB}/crypto/sha256.c
    ${WPAS_LIB}/crypto/sha256-internal.c
    ${WPAS_LIB}/crypto/sha256-prf.c
    ${WPAS_LIB}/crypto/sha384-internal.c
    ${WPAS_LIB}/crypto/sha512-internal.c
    ${WPAS_LIB}/utils/common.c
    ${WPAS_LIB}/utils/os_win32.c
    ${WPAS_LIB}/utils/wpa_debug.c
    ${WPAS_LIB}/utils/wpabuf.c)

add_executable(wpa_passphrase ${WPA_PASSPHRASE_SOURCE})
set_module_type(wpa_passphrase win32cui)
target_compile_definitions(wpa_passphrase PRIVATE ${WPAS_DEFINITIONS})
add_importlibs(wpa_passphrase ws2_32 advapi32 msvcrt kernel32)
add_cd_file(TARGET wpa_passphrase DESTINATION reactos/system32 FOR all)

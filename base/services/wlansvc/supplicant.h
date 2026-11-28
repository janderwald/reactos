/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     wpa_supplicant running inside the service
 */

#ifndef _WLANSVC_SUPPLICANT_H_
#define _WLANSVC_SUPPLICANT_H_

/* Only Windows and NDIS types here, supplicant.c includes the wpa_supplicant
 * headers and the rest of the service includes wlanapi.h */

#define WLANSUP_MAX_NAME_LENGTH 256

typedef enum _WLANSUP_STATE
{
    WlanSupStateNotReady,
    WlanSupStateDisconnected,
    WlanSupStateDiscovering,
    WlanSupStateAssociating,
    WlanSupStateAuthenticating,
    WlanSupStateConnected
} WLANSUP_STATE;

typedef struct _WLANSUP_INTERFACE_INFO
{
    GUID Guid;
    WCHAR Description[256];
    WLANSUP_STATE State;
} WLANSUP_INTERFACE_INFO, *PWLANSUP_INTERFACE_INFO;

typedef enum _WLANSUP_SECURITY
{
    /* A network of the wpa_supplicant configuration file, by name */
    WlanSupSecurityConfigured,
    WlanSupSecurityOpen,
    WlanSupSecurityWep,
    WlanSupSecurityWpaPsk,
    WlanSupSecurityRsnPsk
} WLANSUP_SECURITY;

typedef enum _WLANSUP_CIPHER
{
    WlanSupCipherAny,
    WlanSupCipherTkip,
    WlanSupCipherCcmp
} WLANSUP_CIPHER;

typedef struct _WLANSUP_CONNECT
{
    WLANSUP_SECURITY Security;
    /* WlanSupSecurityConfigured: id_str or SSID of the network, UTF-8 */
    PCSTR pszNetworkName;
    /* Name of the WLAN profile, reported in the notifications */
    WCHAR ProfileName[WLANSUP_MAX_NAME_LENGTH];
    UCHAR Ssid[32];
    ULONG SsidLength;
    BOOL bAdhoc;
    WLANSUP_CIPHER Cipher;
    /* Passphrase or 64 hex digits for WPA, 5/13 characters or 10/26 hex
     * digits for WEP */
    CHAR Key[65];
} WLANSUP_CONNECT, *PWLANSUP_CONNECT;

/* A profile of the profile store, the supplicant gets a network for it */
typedef struct _WLANSUP_PROFILE
{
    BOOL bAutoConnect;
    WLANSUP_CONNECT Connect;
} WLANSUP_PROFILE, *PWLANSUP_PROFILE;

typedef enum _WLANSUP_EVENT
{
    WlanSupEventInterfaceArrival,
    WlanSupEventScanComplete,
    WlanSupEventScanFail,
    /* The link, MSM notifications */
    WlanSupEventAssociating,
    WlanSupEventAssociated,
    WlanSupEventAuthenticating,
    WlanSupEventLinkConnected,
    WlanSupEventLinkDisconnected,
    /* The connection, ACM notifications */
    WlanSupEventConnectionStart,
    WlanSupEventConnectionComplete,
    WlanSupEventConnectionFail,
    WlanSupEventDisconnected
} WLANSUP_EVENT;

typedef enum _WLANSUP_ORIGIN
{
    /* The supplicant chose the network */
    WlanSupOriginAuto,
    /* WlanConnect with a profile or a configured network */
    WlanSupOriginProfile,
    /* WlanConnect with a temporary profile or without a profile */
    WlanSupOriginTemporary
} WLANSUP_ORIGIN;

typedef struct _WLANSUP_EVENT_DATA
{
    WLANSUP_EVENT Event;
    GUID Guid;
    /* The network of the connection events */
    WLANSUP_ORIGIN Origin;
    WCHAR ProfileName[WLANSUP_MAX_NAME_LENGTH];
    UCHAR Ssid[32];
    ULONG SsidLength;
    UCHAR Bssid[6];
    BOOL bAdhoc;
    BOOL bSecurityEnabled;
    /* WlanSupEventConnectionFail: failed after the association, the key
     * or 802.1X did not work */
    BOOL bSecurityFailure;
    /* WlanSupEventDisconnected: WlanDisconnect did it */
    BOOL bRequested;
} WLANSUP_EVENT_DATA, *PWLANSUP_EVENT_DATA;

/* notify.c, called in the supplicant thread */
VOID
WlanSvcSupplicantEvent(const WLANSUP_EVENT_DATA *pEvent);

DWORD
WlanSupStart(VOID);

VOID
WlanSupStop(VOID);

/* The arrays and lists are allocated with HeapAlloc */
DWORD
WlanSupEnumInterfaces(PWLANSUP_INTERFACE_INFO *ppInterfaces,
                      PDWORD pdwCount);

DWORD
WlanSupGetBssidList(const GUID *pInterfaceGuid,
                    PNDIS_802_11_BSSID_LIST_EX *ppList,
                    PDWORD pdwSize);

/* ERROR_SUCCESS with the SSID when the interface is connected */
DWORD
WlanSupGetAssociation(const GUID *pInterfaceGuid,
                      PNDIS_802_11_SSID pSsid);

DWORD
WlanSupScan(const GUID *pInterfaceGuid);

DWORD
WlanSupConnect(const GUID *pInterfaceGuid,
               const WLANSUP_CONNECT *pConnect);

/* ERROR_NOT_FOUND if no profile network has the name */
DWORD
WlanSupConnectProfile(const GUID *pInterfaceGuid,
                      PCWSTR pszProfileName);

DWORD
WlanSupDisconnect(const GUID *pInterfaceGuid);

/*
 * Makes the networks of the profile store match the profiles, the first
 * profile has the highest priority. Unchanged networks stay connected.
 */
DWORD
WlanSupSetProfiles(const GUID *pInterfaceGuid,
                   const WLANSUP_PROFILE *pProfiles,
                   DWORD dwCount);

#endif /* _WLANSVC_SUPPLICANT_H_ */

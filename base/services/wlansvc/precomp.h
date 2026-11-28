#ifndef _WLANSVC_PCH_
#define _WLANSVC_PCH_

#include <stdarg.h>

#define WIN32_NO_STATUS
#define _INC_WINDOWS
#define COM_NO_WINDOWS_H

#include <windef.h>
#include <winbase.h>
#include <winnls.h>
#include <winreg.h>
#include <winsvc.h>
#include <wlansvc_s.h>

#include <ndk/rtlfuncs.h>
#include <ndk/obfuncs.h>

#include "supplicant.h"

typedef struct _WLANSVCHANDLE
{
    LIST_ENTRY WlanSvcHandleListEntry;
    DWORD      dwClientVersion;
    /* A client handle: the registered notification sources and the
     * handle the client receives them on */
    DWORD      dwNotifSource;
    struct _WLANSVCHANDLE *pNotificationHandle;
    /* A notification handle: its client handle and the queue */
    BOOL       bNotificationHandle;
    struct _WLANSVCHANDLE *pClientHandle;
    LIST_ENTRY NotificationQueue;
    DWORD      dwQueueLength;
    HANDLE     hNotificationEvent;
    /* The client handle was closed */
    BOOL       bClosed;
} WLANSVCHANDLE, *PWLANSVCHANDLE;

/* rpcserver.c, protects the handles and the notification queues */
extern LIST_ENTRY WlanSvcHandleListHead;
extern CRITICAL_SECTION WlanSvcHandleLock;

VOID
WlanSvcInitHandles(VOID);

/* notify.c */
VOID
WlanSvcPostNotification(DWORD dwSource,
                        DWORD dwCode,
                        const GUID *pInterfaceGuid,
                        const VOID *pData,
                        DWORD dwDataSize);

VOID
WlanSvcFlushNotifications(PWLANSVCHANDLE pHandle);

DWORD
WlanSvcGetNotification(PWLANSVCHANDLE pNotificationHandle,
                       PWLAN_NOTIFICATION_DATA *ppNotificationData);

/* ndis.c */
DWORD
WlanSvcQueryOid(HANDLE hAdapter,
                NDIS_OID Oid,
                PVOID pData,
                DWORD dwDataSize,
                PDWORD pdwWritten);

DWORD
WlanSvcGetAdapterGuid(DWORD dwIndex,
                      GUID *pGuid);

DWORD
WlanSvcOpenAdapterByIndex(DWORD dwIndex,
                          HANDLE *phAdapter,
                          GUID *pGuid);

VOID
WlanSvcGetAdapterDescription(HANDLE hAdapter,
                             PWSTR pszDescription,
                             DWORD cchDescription);

PNDIS_WLAN_BSSID_EX
WlanSvcNextBssid(PNDIS_802_11_BSSID_LIST_EX pList,
                 DWORD dwListSize,
                 PNDIS_WLAN_BSSID_EX pCurrent,
                 PULONG pIndex);

BOOL
WlanSvcGetBssidIEs(PNDIS_WLAN_BSSID_EX pBssid,
                   PNDIS_802_11_FIXED_IEs *ppFixed,
                   PUCHAR *ppIEs,
                   PULONG pIELength);

VOID
WlanSvcGetBssidSecurity(PNDIS_WLAN_BSSID_EX pBssid,
                        BOOL *pbSecurityEnabled,
                        DOT11_AUTH_ALGORITHM *pAuth,
                        DOT11_CIPHER_ALGORITHM *pCipher);

DOT11_PHY_TYPE
WlanSvcGetBssidPhyType(PNDIS_WLAN_BSSID_EX pBssid);

WLAN_SIGNAL_QUALITY
WlanSvcRssiToQuality(LONG lRssi);

/* profile.c */
DWORD
WlanSvcParseProfileXml(PCWSTR pszXml,
                       PWLANSUP_CONNECT pConnect);

BOOL
WlanSvcIsValidProfileName(PCWSTR pszName);

BOOL
WlanSvcGetProfileName(PCWSTR pszXml,
                      PWSTR pszName,
                      DWORD cchName);

PWSTR
WlanSvcSetProfileName(PCWSTR pszXml,
                      PCWSTR pszName);

BOOL
WlanSvcIsAutoConnectProfile(PCWSTR pszXml);

PWSTR
WlanSvcProfileXmlForClient(PCWSTR pszXml,
                           BOOL bPlainTextKey);

/* store.c */
VOID
WlanSvcInitProfileStore(VOID);

DWORD
WlanSvcSyncProfiles(const GUID *pInterfaceGuid);

DWORD
WlanSvcStoreGetProfiles(const GUID *pInterfaceGuid,
                        PWLANSUP_PROFILE *ppProfiles,
                        PDWORD pdwCount);

DWORD
WlanSvcStoreSetProfile(const GUID *pInterfaceGuid,
                       PCWSTR pszXml,
                       BOOL bOverwrite,
                       PDWORD pdwReasonCode);

DWORD
WlanSvcStoreGetProfile(const GUID *pInterfaceGuid,
                       PCWSTR pszName,
                       BOOL bPlainTextKey,
                       PWSTR *ppszXml);

DWORD
WlanSvcStoreDeleteProfile(const GUID *pInterfaceGuid,
                          PCWSTR pszName);

DWORD
WlanSvcStoreRenameProfile(const GUID *pInterfaceGuid,
                          PCWSTR pszOldName,
                          PCWSTR pszNewName);

DWORD
WlanSvcStoreSetPosition(const GUID *pInterfaceGuid,
                        PCWSTR pszName,
                        DWORD dwPosition);

DWORD
WlanSvcStoreSetList(const GUID *pInterfaceGuid,
                    DWORD dwCount,
                    PCWSTR *ppszNames);

DWORD
WlanSvcStoreGetList(const GUID *pInterfaceGuid,
                    PWLAN_PROFILE_INFO_LIST *ppList);

#endif /* _WLANSVC_PCH_ */

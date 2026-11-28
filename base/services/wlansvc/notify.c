/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Notifications
 *
 * A client registers the notification sources on its handle and receives
 * the notifications on a second handle with _RpcAsyncGetNotification, see
 * _RpcOpenNotificationHandle. Each notification handle has a queue.
 */

#include "precomp.h"

#define NDEBUG
#include <debug.h>

/* A client which does not get its notifications loses the oldest ones */
#define MAX_QUEUED_NOTIFICATIONS 64

/* _RpcAsyncGetNotification returns ERROR_TIMEOUT after it, the client
 * calls again. A client which went away does not keep a thread forever. */
#define NOTIFICATION_WAIT_MS (30 * 1000)

typedef struct _WLANSVC_NOTIFICATION
{
    LIST_ENTRY ListEntry;
    WLAN_NOTIFICATION_DATA Data;
    /* pData points behind the structure */
} WLANSVC_NOTIFICATION, *PWLANSVC_NOTIFICATION;

VOID
WlanSvcPostNotification(DWORD dwSource,
                        DWORD dwCode,
                        const GUID *pInterfaceGuid,
                        const VOID *pData,
                        DWORD dwDataSize)
{
    PWLANSVCHANDLE pHandle, pNotificationHandle;
    PWLANSVC_NOTIFICATION pNotification;
    PLIST_ENTRY pEntry;

    EnterCriticalSection(&WlanSvcHandleLock);

    for (pEntry = WlanSvcHandleListHead.Flink; pEntry != &WlanSvcHandleListHead; pEntry = pEntry->Flink)
    {
        pHandle = CONTAINING_RECORD(pEntry, WLANSVCHANDLE, WlanSvcHandleListEntry);
        if (pHandle->bNotificationHandle ||
            !(pHandle->dwNotifSource & dwSource) ||
            !pHandle->pNotificationHandle)
        {
            continue;
        }

        pNotificationHandle = pHandle->pNotificationHandle;
        if (pNotificationHandle->dwQueueLength >= MAX_QUEUED_NOTIFICATIONS)
        {
            pNotification = CONTAINING_RECORD(RemoveHeadList(&pNotificationHandle->NotificationQueue),
                                              WLANSVC_NOTIFICATION, ListEntry);
            HeapFree(GetProcessHeap(), 0, pNotification);
            pNotificationHandle->dwQueueLength--;
        }

        pNotification = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*pNotification) + dwDataSize);
        if (!pNotification)
            continue;

        pNotification->Data.NotificationSource = dwSource;
        pNotification->Data.NotificationCode = dwCode;
        if (pInterfaceGuid)
            pNotification->Data.InterfaceGuid = *pInterfaceGuid;
        pNotification->Data.dwDataSize = dwDataSize;
        if (dwDataSize)
        {
            pNotification->Data.pData = pNotification + 1;
            CopyMemory(pNotification->Data.pData, pData, dwDataSize);
        }

        InsertTailList(&pNotificationHandle->NotificationQueue, &pNotification->ListEntry);
        pNotificationHandle->dwQueueLength++;
        SetEvent(pNotificationHandle->hNotificationEvent);
    }

    LeaveCriticalSection(&WlanSvcHandleLock);
}

/* The caller holds WlanSvcHandleLock */
VOID
WlanSvcFlushNotifications(PWLANSVCHANDLE pHandle)
{
    PWLANSVC_NOTIFICATION pNotification;

    while (!IsListEmpty(&pHandle->NotificationQueue))
    {
        pNotification = CONTAINING_RECORD(RemoveHeadList(&pHandle->NotificationQueue),
                                          WLANSVC_NOTIFICATION, ListEntry);
        HeapFree(GetProcessHeap(), 0, pNotification);
    }
    pHandle->dwQueueLength = 0;
}

/* Waits for the next notification of the notification handle */
DWORD
WlanSvcGetNotification(PWLANSVCHANDLE pNotificationHandle,
                       PWLAN_NOTIFICATION_DATA *ppNotificationData)
{
    PWLANSVC_NOTIFICATION pNotification = NULL;
    PWLAN_NOTIFICATION_DATA pData;

    *ppNotificationData = NULL;

    for (;;)
    {
        EnterCriticalSection(&WlanSvcHandleLock);

        if (pNotificationHandle->bClosed)
        {
            LeaveCriticalSection(&WlanSvcHandleLock);
            return ERROR_INVALID_HANDLE;
        }

        if (!IsListEmpty(&pNotificationHandle->NotificationQueue))
        {
            pNotification = CONTAINING_RECORD(RemoveHeadList(&pNotificationHandle->NotificationQueue),
                                              WLANSVC_NOTIFICATION, ListEntry);
            pNotificationHandle->dwQueueLength--;
            LeaveCriticalSection(&WlanSvcHandleLock);
            break;
        }

        LeaveCriticalSection(&WlanSvcHandleLock);

        if (WaitForSingleObject(pNotificationHandle->hNotificationEvent, NOTIFICATION_WAIT_MS) != WAIT_OBJECT_0)
            return ERROR_TIMEOUT;
    }

    pData = midl_user_allocate(sizeof(*pData));
    if (!pData)
    {
        HeapFree(GetProcessHeap(), 0, pNotification);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    *pData = pNotification->Data;
    pData->pData = NULL;
    if (pNotification->Data.dwDataSize)
    {
        pData->pData = midl_user_allocate(pNotification->Data.dwDataSize);
        if (!pData->pData)
        {
            midl_user_free(pData);
            HeapFree(GetProcessHeap(), 0, pNotification);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        CopyMemory(pData->pData, pNotification->Data.pData, pNotification->Data.dwDataSize);
    }

    HeapFree(GetProcessHeap(), 0, pNotification);

    *ppNotificationData = pData;
    return ERROR_SUCCESS;
}

static
WLAN_CONNECTION_MODE
WlanSvcGetConnectionMode(const WLANSUP_EVENT_DATA *pEvent)
{
    switch (pEvent->Origin)
    {
        case WlanSupOriginProfile:
            return wlan_connection_mode_profile;
        case WlanSupOriginTemporary:
            return wlan_connection_mode_temporary_profile;
        default:
            return wlan_connection_mode_auto;
    }
}

static
VOID
WlanSvcPostConnection(const WLANSUP_EVENT_DATA *pEvent,
                      DWORD dwCode,
                      WLAN_REASON_CODE ReasonCode)
{
    WLAN_CONNECTION_NOTIFICATION_DATA Data;

    ZeroMemory(&Data, sizeof(Data));
    Data.wlanConnectionMode = WlanSvcGetConnectionMode(pEvent);
    lstrcpynW(Data.strProfileName, pEvent->ProfileName, ARRAYSIZE(Data.strProfileName));
    Data.dot11Ssid.uSSIDLength = min(pEvent->SsidLength, DOT11_SSID_MAX_LENGTH);
    CopyMemory(Data.dot11Ssid.ucSSID, pEvent->Ssid, Data.dot11Ssid.uSSIDLength);
    Data.dot11BssType = pEvent->bAdhoc ? dot11_BSS_type_independent : dot11_BSS_type_infrastructure;
    Data.bSecurityEnabled = pEvent->bSecurityEnabled;
    Data.wlanReasonCode = ReasonCode;
    /* No profile XML, an empty string */
    Data.strProfileXml[0] = UNICODE_NULL;

    WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM, dwCode, &pEvent->Guid, &Data, sizeof(Data));
}

static
VOID
WlanSvcPostLink(const WLANSUP_EVENT_DATA *pEvent,
                DWORD dwCode)
{
    WLAN_MSM_NOTIFICATION_DATA Data;

    ZeroMemory(&Data, sizeof(Data));
    Data.wlanConnectionMode = WlanSvcGetConnectionMode(pEvent);
    lstrcpynW(Data.strProfileName, pEvent->ProfileName, ARRAYSIZE(Data.strProfileName));
    Data.dot11Ssid.uSSIDLength = min(pEvent->SsidLength, DOT11_SSID_MAX_LENGTH);
    CopyMemory(Data.dot11Ssid.ucSSID, pEvent->Ssid, Data.dot11Ssid.uSSIDLength);
    Data.dot11BssType = pEvent->bAdhoc ? dot11_BSS_type_independent : dot11_BSS_type_infrastructure;
    CopyMemory(Data.dot11MacAddr, pEvent->Bssid, sizeof(Data.dot11MacAddr));
    Data.bSecurityEnabled = pEvent->bSecurityEnabled;
    Data.wlanReasonCode = WLAN_REASON_CODE_SUCCESS;

    WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_MSM, dwCode, &pEvent->Guid, &Data, sizeof(Data));
}

static
DWORD
WINAPI
WlanSvcSyncWorker(PVOID Context)
{
    GUID *pGuid = Context;

    WlanSvcSyncProfiles(pGuid);
    HeapFree(GetProcessHeap(), 0, pGuid);
    return 0;
}

/* Called in the supplicant thread, see supplicant.h */
VOID
WlanSvcSupplicantEvent(const WLANSUP_EVENT_DATA *pEvent)
{
    WLAN_REASON_CODE ReasonCode;
    GUID *pGuid;

    switch (pEvent->Event)
    {
        case WlanSupEventInterfaceArrival:
            /* The store lock may be held by a thread waiting for the
             * supplicant thread, the profiles are added in a work item */
            pGuid = HeapAlloc(GetProcessHeap(), 0, sizeof(*pGuid));
            if (pGuid)
            {
                *pGuid = pEvent->Guid;
                if (!QueueUserWorkItem(WlanSvcSyncWorker, pGuid, WT_EXECUTEDEFAULT))
                    HeapFree(GetProcessHeap(), 0, pGuid);
            }
            WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM,
                                    wlan_notification_acm_interface_arrival,
                                    &pEvent->Guid, NULL, 0);
            break;

        case WlanSupEventScanComplete:
            WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM,
                                    wlan_notification_acm_scan_complete,
                                    &pEvent->Guid, NULL, 0);
            break;

        case WlanSupEventScanFail:
            ReasonCode = WLAN_REASON_CODE_UNKNOWN;
            WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM,
                                    wlan_notification_acm_scan_fail,
                                    &pEvent->Guid, &ReasonCode, sizeof(ReasonCode));
            break;

        case WlanSupEventAssociating:
            WlanSvcPostLink(pEvent, wlan_notification_msm_associating);
            break;

        case WlanSupEventAssociated:
            WlanSvcPostLink(pEvent, wlan_notification_msm_associated);
            break;

        case WlanSupEventAuthenticating:
            WlanSvcPostLink(pEvent, wlan_notification_msm_authenticating);
            break;

        case WlanSupEventLinkConnected:
            WlanSvcPostLink(pEvent, wlan_notification_msm_connected);
            break;

        case WlanSupEventLinkDisconnected:
            WlanSvcPostLink(pEvent, wlan_notification_msm_disconnected);
            break;

        case WlanSupEventConnectionStart:
            WlanSvcPostConnection(pEvent, wlan_notification_acm_connection_start, WLAN_REASON_CODE_SUCCESS);
            break;

        case WlanSupEventConnectionComplete:
            WlanSvcPostConnection(pEvent, wlan_notification_acm_connection_complete, WLAN_REASON_CODE_SUCCESS);
            break;

        case WlanSupEventConnectionFail:
            /* As on Windows the attempt fails, then the connection completes */
            ReasonCode = pEvent->bSecurityFailure ? WLAN_REASON_CODE_SECURITY_FAILURE :
                                                    WLAN_REASON_CODE_ASSOCIATION_FAILURE;
            WlanSvcPostConnection(pEvent, wlan_notification_acm_connection_attempt_fail, ReasonCode);
            WlanSvcPostConnection(pEvent, wlan_notification_acm_connection_complete, ReasonCode);
            break;

        case WlanSupEventDisconnected:
            WlanSvcPostConnection(pEvent, wlan_notification_acm_disconnected,
                                  pEvent->bRequested ? WLAN_REASON_CODE_SUCCESS :
                                                       WLAN_REASON_CODE_DRIVER_DISCONNECTED);
            break;
    }
}

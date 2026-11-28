/*
 * PROJECT:     ReactOS WLAN API
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Notifications
 *
 * The calls of a context handle are serialized, so the notifications are
 * received on a second handle of the service. A thread per client handle
 * waits for them and calls the callback.
 */

#define WIN32_NO_STATUS
#define _INC_WINDOWS
#define COM_NO_WINDOWS_H
#include <stdarg.h>
#include <string.h>
#include <windef.h>
#include <winbase.h>
#include <wlansvc_c.h>

#include <wine/debug.h>

WINE_DEFAULT_DEBUG_CHANNEL(wlanapi);

DWORD
WlanRpcStatusToWinError(RPC_STATUS Status);

typedef struct _WLAN_CLIENT_NOTIFY
{
    struct _WLAN_CLIENT_NOTIFY *Next;
    HANDLE hClientHandle;
    WLANSVC_RPC_HANDLE hNotificationHandle;
    HANDLE hThread;
    DWORD dwThreadId;
    WLAN_NOTIFICATION_CALLBACK Callback;
    PVOID pContext;
    BOOL bIgnoreDuplicate;
    /* WlanCloseHandle was called in the callback, the thread cleans up */
    BOOL bDetached;
    /* The last notification, for bIgnoreDuplicate */
    PWLAN_NOTIFICATION_DATA pLast;
} WLAN_CLIENT_NOTIFY, *PWLAN_CLIENT_NOTIFY;

static CRITICAL_SECTION NotifyLock;
static LONG NotifyLockState;
static PWLAN_CLIENT_NOTIFY NotifyList;

/* No DllMain, the lock is created by the first user */
static
VOID
WlanInitNotifyLock(VOID)
{
    if (InterlockedCompareExchange(&NotifyLockState, 1, 0) == 0)
    {
        InitializeCriticalSection(&NotifyLock);
        InterlockedExchange(&NotifyLockState, 2);
    }
    else
    {
        while (NotifyLockState != 2)
            Sleep(0);
    }
}

static
PWLAN_CLIENT_NOTIFY
WlanFindNotify(HANDLE hClientHandle)
{
    PWLAN_CLIENT_NOTIFY pNotify;

    for (pNotify = NotifyList; pNotify; pNotify = pNotify->Next)
    {
        if (pNotify->hClientHandle == hClientHandle)
            return pNotify;
    }

    return NULL;
}

static
VOID
WlanFreeNotificationData(PWLAN_NOTIFICATION_DATA pData)
{
    if (!pData)
        return;

    if (pData->pData)
        midl_user_free(pData->pData);
    midl_user_free(pData);
}

/* Keeps a copy of the notification, returns TRUE if it is the same as the
 * last one. The caller holds NotifyLock. */
static
BOOL
WlanCheckDuplicate(PWLAN_CLIENT_NOTIFY pNotify,
                   const WLAN_NOTIFICATION_DATA *pData)
{
    PWLAN_NOTIFICATION_DATA pLast = pNotify->pLast;
    PWLAN_NOTIFICATION_DATA pCopy;

    if (pLast &&
        pLast->NotificationSource == pData->NotificationSource &&
        pLast->NotificationCode == pData->NotificationCode &&
        IsEqualGUID(&pLast->InterfaceGuid, &pData->InterfaceGuid) &&
        pLast->dwDataSize == pData->dwDataSize &&
        (pData->dwDataSize == 0 || memcmp(pLast->pData, pData->pData, pData->dwDataSize) == 0))
    {
        return TRUE;
    }

    pCopy = midl_user_allocate(sizeof(*pCopy));
    if (!pCopy)
        return FALSE;

    *pCopy = *pData;
    pCopy->pData = NULL;
    if (pData->dwDataSize)
    {
        pCopy->pData = midl_user_allocate(pData->dwDataSize);
        if (!pCopy->pData)
        {
            midl_user_free(pCopy);
            return FALSE;
        }
        memcpy(pCopy->pData, pData->pData, pData->dwDataSize);
    }

    WlanFreeNotificationData(pNotify->pLast);
    pNotify->pLast = pCopy;
    return FALSE;
}

static
DWORD
WINAPI
WlanNotificationThread(LPVOID lpParameter)
{
    PWLAN_CLIENT_NOTIFY pNotify = lpParameter;
    PWLAN_NOTIFICATION_DATA pData;
    WLAN_NOTIFICATION_CALLBACK Callback;
    PVOID pContext;
    DWORD dwResult;
    BOOL bDetached;

    for (;;)
    {
        pData = NULL;

        RpcTryExcept
        {
            dwResult = _RpcAsyncGetNotification(pNotify->hNotificationHandle, &pData);
        }
        RpcExcept(EXCEPTION_EXECUTE_HANDLER)
        {
            dwResult = WlanRpcStatusToWinError(RpcExceptionCode());
        }
        RpcEndExcept;

        /* No notification for a while */
        if (dwResult == ERROR_TIMEOUT)
            continue;

        /* ERROR_INVALID_HANDLE: the client handle was closed */
        if (dwResult != ERROR_SUCCESS)
            break;

        if (!pData)
            continue;

        EnterCriticalSection(&NotifyLock);
        Callback = pNotify->Callback;
        pContext = pNotify->pContext;
        if (Callback && pNotify->bIgnoreDuplicate && WlanCheckDuplicate(pNotify, pData))
            Callback = NULL;
        LeaveCriticalSection(&NotifyLock);

        if (Callback)
            Callback(pData, pContext);

        WlanFreeNotificationData(pData);
    }

    TRACE("Notification thread ends, %lu\n", dwResult);

    RpcTryExcept
    {
        _RpcCloseHandle(&pNotify->hNotificationHandle);
    }
    RpcExcept(EXCEPTION_EXECUTE_HANDLER)
    {
        /* The service is gone */
        RpcSsDestroyClientContext(&pNotify->hNotificationHandle);
    }
    RpcEndExcept;

    EnterCriticalSection(&NotifyLock);
    bDetached = pNotify->bDetached;
    LeaveCriticalSection(&NotifyLock);

    if (bDetached)
    {
        CloseHandle(pNotify->hThread);
        WlanFreeNotificationData(pNotify->pLast);
        HeapFree(GetProcessHeap(), 0, pNotify);
    }

    return 0;
}

/* Opens the notification handle and starts the thread once per handle */
static
DWORD
WlanStartNotifications(HANDLE hClientHandle)
{
    PWLAN_CLIENT_NOTIFY pNotify;
    DWORD dwResult;

    EnterCriticalSection(&NotifyLock);
    pNotify = WlanFindNotify(hClientHandle);
    LeaveCriticalSection(&NotifyLock);
    if (pNotify)
        return ERROR_SUCCESS;

    pNotify = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*pNotify));
    if (!pNotify)
        return ERROR_NOT_ENOUGH_MEMORY;
    pNotify->hClientHandle = hClientHandle;

    RpcTryExcept
    {
        dwResult = _RpcOpenNotificationHandle(hClientHandle, &pNotify->hNotificationHandle);
    }
    RpcExcept(EXCEPTION_EXECUTE_HANDLER)
    {
        dwResult = WlanRpcStatusToWinError(RpcExceptionCode());
    }
    RpcEndExcept;

    if (dwResult != ERROR_SUCCESS)
    {
        HeapFree(GetProcessHeap(), 0, pNotify);
        /* Another thread registered at the same time */
        return (dwResult == ERROR_ALREADY_EXISTS) ? ERROR_SUCCESS : dwResult;
    }

    EnterCriticalSection(&NotifyLock);

    pNotify->hThread = CreateThread(NULL, 0, WlanNotificationThread, pNotify, 0, &pNotify->dwThreadId);
    if (!pNotify->hThread)
    {
        dwResult = GetLastError();
        LeaveCriticalSection(&NotifyLock);

        RpcTryExcept
        {
            _RpcCloseHandle(&pNotify->hNotificationHandle);
        }
        RpcExcept(EXCEPTION_EXECUTE_HANDLER)
        {
            RpcSsDestroyClientContext(&pNotify->hNotificationHandle);
        }
        RpcEndExcept;

        HeapFree(GetProcessHeap(), 0, pNotify);
        return dwResult;
    }

    pNotify->Next = NotifyList;
    NotifyList = pNotify;

    LeaveCriticalSection(&NotifyLock);
    return ERROR_SUCCESS;
}

/* WlanCloseHandle, the service has ended the wait of the thread */
VOID
WlanCloseNotifications(HANDLE hClientHandle)
{
    PWLAN_CLIENT_NOTIFY *ppNotify, pNotify = NULL;

    if (NotifyLockState != 2)
        return;

    EnterCriticalSection(&NotifyLock);
    for (ppNotify = &NotifyList; *ppNotify; ppNotify = &(*ppNotify)->Next)
    {
        if ((*ppNotify)->hClientHandle == hClientHandle)
        {
            pNotify = *ppNotify;
            *ppNotify = pNotify->Next;
            break;
        }
    }

    if (pNotify)
    {
        pNotify->Callback = NULL;

        /* Called in the callback, the thread cannot be waited for */
        if (pNotify->dwThreadId == GetCurrentThreadId())
        {
            pNotify->bDetached = TRUE;
            pNotify = NULL;
        }
    }
    LeaveCriticalSection(&NotifyLock);

    if (!pNotify)
        return;

    WaitForSingleObject(pNotify->hThread, INFINITE);
    CloseHandle(pNotify->hThread);
    WlanFreeNotificationData(pNotify->pLast);
    HeapFree(GetProcessHeap(), 0, pNotify);
}

DWORD
WINAPI
WlanRegisterNotification(IN HANDLE hClientHandle,
                         IN DWORD dwNotifSource,
                         IN BOOL bIgnoreDuplicate,
                         WLAN_NOTIFICATION_CALLBACK funcCallback,
                         PVOID pCallbackContext,
                         PVOID pReserved,
                         PDWORD pdwPrevNotifSource)
{
    PWLAN_CLIENT_NOTIFY pNotify;
    DWORD dwPrevNotifSource = WLAN_NOTIFICATION_SOURCE_NONE;
    DWORD dwResult;

    if ((pReserved != NULL) || (hClientHandle == NULL) ||
        (dwNotifSource & ~WLAN_NOTIFICATION_SOURCE_ALL) ||
        (dwNotifSource != WLAN_NOTIFICATION_SOURCE_NONE && funcCallback == NULL))
    {
        return ERROR_INVALID_PARAMETER;
    }

    WlanInitNotifyLock();

    if (dwNotifSource != WLAN_NOTIFICATION_SOURCE_NONE)
    {
        dwResult = WlanStartNotifications(hClientHandle);
        if (dwResult != ERROR_SUCCESS)
            return dwResult;
    }

    /* Before the service sends them */
    EnterCriticalSection(&NotifyLock);
    pNotify = WlanFindNotify(hClientHandle);
    if (pNotify)
    {
        pNotify->Callback = (dwNotifSource != WLAN_NOTIFICATION_SOURCE_NONE) ? funcCallback : NULL;
        pNotify->pContext = pCallbackContext;
        pNotify->bIgnoreDuplicate = bIgnoreDuplicate;
        WlanFreeNotificationData(pNotify->pLast);
        pNotify->pLast = NULL;
    }
    LeaveCriticalSection(&NotifyLock);

    RpcTryExcept
    {
        dwResult = _RpcRegisterNotification(hClientHandle, dwNotifSource, &dwPrevNotifSource);
    }
    RpcExcept(EXCEPTION_EXECUTE_HANDLER)
    {
        dwResult = WlanRpcStatusToWinError(RpcExceptionCode());
    }
    RpcEndExcept;

    if (dwResult == ERROR_SUCCESS && pdwPrevNotifSource)
        *pdwPrevNotifSource = dwPrevNotifSource;

    return dwResult;
}

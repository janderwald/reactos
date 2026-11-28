/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL - See COPYING in the top level directory
 * FILE:        base/services/wlansvc/rpcserver.c
 * PURPOSE:     RPC server interface
 * COPYRIGHT:   Copyright 2009 Christoph von Wittich
 */

#include "precomp.h"

#define NDEBUG
#include <debug.h>

LIST_ENTRY WlanSvcHandleListHead;
CRITICAL_SECTION WlanSvcHandleLock;

/* Before the supplicant starts, it posts notifications */
VOID
WlanSvcInitHandles(VOID)
{
    InitializeListHead(&WlanSvcHandleListHead);
    InitializeCriticalSection(&WlanSvcHandleLock);
}

DWORD WINAPI RpcThreadRoutine(LPVOID lpParameter)
{
    RPC_STATUS Status;

    Status =RpcServerUseProtseqEpW(L"ncalrpc", 20, L"wlansvc", NULL);
    if (Status != RPC_S_OK)
    {
        DPRINT("RpcServerUseProtseqEpW() failed (Status %lx)\n", Status);
        return 0;
    }

    Status = RpcServerRegisterIf(wlansvc_interface_v1_0_s_ifspec, NULL, NULL);
    if (Status != RPC_S_OK)
    {
        DPRINT("RpcServerRegisterIf() failed (Status %lx)\n", Status);
        return 0;
    }

    Status = RpcServerListen(1, RPC_C_LISTEN_MAX_CALLS_DEFAULT, 0);
    if (Status != RPC_S_OK)
    {
        DPRINT("RpcServerListen() failed (Status %lx)\n", Status);
    }

    DPRINT("RpcServerListen finished\n");
    return 0;
}

/* The calls of a context handle are serialized, a handle found here stays
 * valid during the call */
PWLANSVCHANDLE WlanSvcGetHandleEntry(LPWLANSVC_RPC_HANDLE ClientHandle)
{
    PLIST_ENTRY CurrentEntry;
    PWLANSVCHANDLE lpWlanSvcHandle;
    PWLANSVCHANDLE lpFound = NULL;

    EnterCriticalSection(&WlanSvcHandleLock);

    CurrentEntry = WlanSvcHandleListHead.Flink;
    while (CurrentEntry != &WlanSvcHandleListHead)
    {
        lpWlanSvcHandle = CONTAINING_RECORD(CurrentEntry,
                                        WLANSVCHANDLE,
                                        WlanSvcHandleListEntry);
        CurrentEntry = CurrentEntry->Flink;

        if (lpWlanSvcHandle == (PWLANSVCHANDLE) ClientHandle)
        {
            lpFound = lpWlanSvcHandle;
            break;
        }
    }

    LeaveCriticalSection(&WlanSvcHandleLock);
    return lpFound;
}

/* A handle for the calls of the WLAN API, not a notification handle */
static
PWLANSVCHANDLE
WlanSvcGetClientHandle(WLANSVC_RPC_HANDLE hClientHandle)
{
    PWLANSVCHANDLE lpWlanSvcHandle = WlanSvcGetHandleEntry(hClientHandle);

    return (lpWlanSvcHandle && !lpWlanSvcHandle->bNotificationHandle) ? lpWlanSvcHandle : NULL;
}

static
VOID
WlanSvcFreeHandle(PWLANSVCHANDLE lpWlanSvcHandle)
{
    PWLANSVCHANDLE lpOther;

    EnterCriticalSection(&WlanSvcHandleLock);

    RemoveEntryList(&lpWlanSvcHandle->WlanSvcHandleListEntry);

    if (lpWlanSvcHandle->bNotificationHandle)
    {
        lpOther = lpWlanSvcHandle->pClientHandle;
        if (lpOther)
            lpOther->pNotificationHandle = NULL;
        WlanSvcFlushNotifications(lpWlanSvcHandle);
    }
    else
    {
        /* Ends the wait of the notification thread of the client */
        lpOther = lpWlanSvcHandle->pNotificationHandle;
        if (lpOther)
        {
            lpOther->pClientHandle = NULL;
            lpOther->bClosed = TRUE;
            SetEvent(lpOther->hNotificationEvent);
        }
    }

    LeaveCriticalSection(&WlanSvcHandleLock);

    if (lpWlanSvcHandle->hNotificationEvent)
        CloseHandle(lpWlanSvcHandle->hNotificationEvent);
    HeapFree(GetProcessHeap(), 0, lpWlanSvcHandle);
}

/* Administrators may see the keys of the profiles */
static
BOOL
WlanSvcIsCallerAdmin(VOID)
{
    SID_IDENTIFIER_AUTHORITY NtAuthority = {SECURITY_NT_AUTHORITY};
    PSID pAdminSid = NULL, pSystemSid = NULL;
    BOOL bAdmin = FALSE, bSystem = FALSE;

    if (RpcImpersonateClient(NULL) != RPC_S_OK)
        return FALSE;

    if (AllocateAndInitializeSid(&NtAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0, &pAdminSid))
    {
        if (!CheckTokenMembership(NULL, pAdminSid, &bAdmin))
            bAdmin = FALSE;
        FreeSid(pAdminSid);
    }

    if (AllocateAndInitializeSid(&NtAuthority, 1, SECURITY_LOCAL_SYSTEM_RID,
                                 0, 0, 0, 0, 0, 0, 0, &pSystemSid))
    {
        if (!CheckTokenMembership(NULL, pSystemSid, &bSystem))
            bSystem = FALSE;
        FreeSid(pSystemSid);
    }

    RpcRevertToSelf();
    return bAdmin || bSystem;
}

DWORD _RpcOpenHandle(
    wchar_t *arg_1,
    DWORD dwClientVersion,
    DWORD *pdwNegotiatedVersion,
    LPWLANSVC_RPC_HANDLE phClientHandle)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    lpWlanSvcHandle = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WLANSVCHANDLE));
    if (lpWlanSvcHandle == NULL)
    {
        DPRINT1("Failed to allocate Heap!\n");
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    if (dwClientVersion > 2)
        dwClientVersion = 2;

    if (dwClientVersion < 1)
        dwClientVersion = 1;

    lpWlanSvcHandle->dwClientVersion = dwClientVersion;
    InitializeListHead(&lpWlanSvcHandle->NotificationQueue);
    *pdwNegotiatedVersion = dwClientVersion;

    EnterCriticalSection(&WlanSvcHandleLock);
    InsertTailList(&WlanSvcHandleListHead, &lpWlanSvcHandle->WlanSvcHandleListEntry);
    LeaveCriticalSection(&WlanSvcHandleLock);
    *phClientHandle = lpWlanSvcHandle;

    return ERROR_SUCCESS;
}

DWORD _RpcCloseHandle(
    LPWLANSVC_RPC_HANDLE phClientHandle)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    lpWlanSvcHandle = WlanSvcGetHandleEntry(*phClientHandle);
    if (!lpWlanSvcHandle)
    {
        return ERROR_INVALID_HANDLE;
    }

    WlanSvcFreeHandle(lpWlanSvcHandle);

    /* Destroys the context handle, no rundown for it */
    *phClientHandle = NULL;

    return ERROR_SUCCESS;
}

DWORD _RpcOpenNotificationHandle(
    WLANSVC_RPC_HANDLE hClientHandle,
    LPWLANSVC_RPC_HANDLE phNotificationHandle)
{
    PWLANSVCHANDLE lpClientHandle, lpNotificationHandle;
    DWORD dwResult = ERROR_SUCCESS;

    lpClientHandle = WlanSvcGetClientHandle(hClientHandle);
    if (!lpClientHandle)
        return ERROR_INVALID_HANDLE;

    lpNotificationHandle = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WLANSVCHANDLE));
    if (!lpNotificationHandle)
        return ERROR_NOT_ENOUGH_MEMORY;

    lpNotificationHandle->dwClientVersion = lpClientHandle->dwClientVersion;
    lpNotificationHandle->bNotificationHandle = TRUE;
    InitializeListHead(&lpNotificationHandle->NotificationQueue);
    lpNotificationHandle->hNotificationEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!lpNotificationHandle->hNotificationEvent)
    {
        dwResult = GetLastError();
        HeapFree(GetProcessHeap(), 0, lpNotificationHandle);
        return dwResult;
    }

    EnterCriticalSection(&WlanSvcHandleLock);
    if (lpClientHandle->pNotificationHandle)
    {
        dwResult = ERROR_ALREADY_EXISTS;
    }
    else
    {
        lpNotificationHandle->pClientHandle = lpClientHandle;
        lpClientHandle->pNotificationHandle = lpNotificationHandle;
        InsertTailList(&WlanSvcHandleListHead, &lpNotificationHandle->WlanSvcHandleListEntry);
    }
    LeaveCriticalSection(&WlanSvcHandleLock);

    if (dwResult != ERROR_SUCCESS)
    {
        CloseHandle(lpNotificationHandle->hNotificationEvent);
        HeapFree(GetProcessHeap(), 0, lpNotificationHandle);
        return dwResult;
    }

    *phNotificationHandle = lpNotificationHandle;
    return ERROR_SUCCESS;
}

DWORD _RpcEnumInterfaces(
    WLANSVC_RPC_HANDLE hClientHandle,
    PWLAN_INTERFACE_INFO_LIST *ppInterfaceList)
{
    static const WLAN_INTERFACE_STATE States[] =
    {
        wlan_interface_state_not_ready,         /* WlanSupStateNotReady */
        wlan_interface_state_disconnected,      /* WlanSupStateDisconnected */
        wlan_interface_state_discovering,       /* WlanSupStateDiscovering */
        wlan_interface_state_associating,       /* WlanSupStateAssociating */
        wlan_interface_state_authenticating,    /* WlanSupStateAuthenticating */
        wlan_interface_state_connected          /* WlanSupStateConnected */
    };
    PWLAN_INTERFACE_INFO_LIST InterfaceList;
    PWLAN_INTERFACE_INFO InterfaceInfo;
    PWLANSUP_INTERFACE_INFO pInterfaces;
    DWORD dwCount, dwResult, i;

    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    /* The interfaces are the 802.11 adapters wpa_supplicant runs on */
    dwResult = WlanSupEnumInterfaces(&pInterfaces, &dwCount);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    InterfaceList = midl_user_allocate(FIELD_OFFSET(WLAN_INTERFACE_INFO_LIST, InterfaceInfo[max(dwCount, 1)]));
    if (!InterfaceList)
    {
        HeapFree(GetProcessHeap(), 0, pInterfaces);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    InterfaceList->dwNumberOfItems = dwCount;
    InterfaceList->dwIndex = 0;
    for (i = 0; i < dwCount; i++)
    {
        InterfaceInfo = &InterfaceList->InterfaceInfo[i];
        InterfaceInfo->InterfaceGuid = pInterfaces[i].Guid;
        lstrcpynW(InterfaceInfo->strInterfaceDescription,
                  pInterfaces[i].Description,
                  ARRAYSIZE(InterfaceInfo->strInterfaceDescription));
        InterfaceInfo->isState = (pInterfaces[i].State < ARRAYSIZE(States)) ?
                                 States[pInterfaces[i].State] :
                                 wlan_interface_state_not_ready;
    }

    HeapFree(GetProcessHeap(), 0, pInterfaces);

    *ppInterfaceList = InterfaceList;
    return ERROR_SUCCESS;
}

DWORD _RpcSetAutoConfigParameter(
    WLANSVC_RPC_HANDLE hClientHandle,
    long OpCode,
    DWORD dwDataSize,
    LPBYTE pData)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcQueryAutoConfigParameter(
    WLANSVC_RPC_HANDLE hClientHandle,
    DWORD OpCode,
    LPDWORD pdwDataSize,
    char **ppData,
    DWORD *pWlanOpcodeValueType)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcGetInterfaceCapability(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    PWLAN_INTERFACE_CAPABILITY *ppCapability)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    lpWlanSvcHandle = WlanSvcGetHandleEntry(hClientHandle);
    if (!lpWlanSvcHandle)
    {
        return ERROR_INVALID_HANDLE;
    }

    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetInterface(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    DWORD OpCode,
    DWORD dwDataSize,
    LPBYTE pData)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcQueryInterface(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    long OpCode,
    LPDWORD pdwDataSize,
    LPBYTE *ppData,
    LPDWORD pWlanOpcodeValueType)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcIhvControl(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    DWORD Type,
    DWORD dwInBufferSize,
    LPBYTE pInBuffer,
    DWORD dwOutBufferSize,
    LPBYTE pOutBuffer,
    LPDWORD pdwBytesReturned)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcScan(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    PDOT11_SSID pDot11Ssid,
    PWLAN_RAW_DATA pIeData)
{
    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    /* NDIS 5.1 has no directed scan and no extra probe IEs, the scan
     * finds all networks. It runs in the background like on Windows,
     * the network and BSS lists have the results a few seconds later */
    return WlanSupScan(pInterfaceGuid);
}

static
BOOL
WlanSvcSameSsid(const NDIS_802_11_SSID *pNdisSsid,
                const DOT11_SSID *pDot11Ssid)
{
    return pNdisSsid->SsidLength == pDot11Ssid->uSSIDLength &&
           pNdisSsid->SsidLength <= DOT11_SSID_MAX_LENGTH &&
           memcmp(pNdisSsid->Ssid, pDot11Ssid->ucSSID, pNdisSsid->SsidLength) == 0;
}

static
DOT11_BSS_TYPE
WlanSvcGetBssType(PNDIS_WLAN_BSSID_EX pBssid)
{
    return (pBssid->InfrastructureMode == Ndis802_11IBSS) ?
           dot11_BSS_type_independent : dot11_BSS_type_infrastructure;
}

/* The authentication of the networks a profile can connect to */
static
BOOL
WlanSvcProfileMatches(const WLANSUP_PROFILE *pProfile,
                      const WLAN_AVAILABLE_NETWORK *pNetwork)
{
    const WLANSUP_CONNECT *pConnect = &pProfile->Connect;

    if (pConnect->SsidLength != pNetwork->dot11Ssid.uSSIDLength ||
        memcmp(pConnect->Ssid, pNetwork->dot11Ssid.ucSSID, pConnect->SsidLength) != 0 ||
        pConnect->bAdhoc != (pNetwork->dot11BssType == dot11_BSS_type_independent))
    {
        return FALSE;
    }

    switch (pConnect->Security)
    {
        case WlanSupSecurityOpen:
            return !pNetwork->bSecurityEnabled;
        case WlanSupSecurityWpaPsk:
            return pNetwork->dot11DefaultAuthAlgorithm == DOT11_AUTH_ALGO_WPA_PSK;
        case WlanSupSecurityRsnPsk:
            return pNetwork->dot11DefaultAuthAlgorithm == DOT11_AUTH_ALGO_RSNA_PSK;
        default:
            return FALSE;
    }
}

/* Gives the networks the name of the first profile for them */
static
VOID
WlanSvcMarkProfileNetworks(const GUID *pInterfaceGuid,
                           PWLAN_AVAILABLE_NETWORK_LIST pNetworkList)
{
    PWLANSUP_PROFILE pProfiles;
    PWLAN_AVAILABLE_NETWORK pNetwork;
    DWORD dwCount, i, j;

    if (WlanSvcStoreGetProfiles(pInterfaceGuid, &pProfiles, &dwCount) != ERROR_SUCCESS || !pProfiles)
        return;

    for (i = 0; i < pNetworkList->dwNumberOfItems; i++)
    {
        pNetwork = &pNetworkList->Network[i];
        for (j = 0; j < dwCount; j++)
        {
            if (WlanSvcProfileMatches(&pProfiles[j], pNetwork))
            {
                lstrcpynW(pNetwork->strProfileName, pProfiles[j].Connect.ProfileName,
                          ARRAYSIZE(pNetwork->strProfileName));
                pNetwork->dwFlags |= WLAN_AVAILABLE_NETWORK_HAS_PROFILE;
                break;
            }
        }
    }

    SecureZeroMemory(pProfiles, dwCount * sizeof(WLANSUP_PROFILE));
    HeapFree(GetProcessHeap(), 0, pProfiles);
}

DWORD _RpcGetAvailableNetworkList(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    DWORD dwFlags,
    WLAN_AVAILABLE_NETWORK_LIST **ppAvailableNetworkList)
{
    PNDIS_802_11_BSSID_LIST_EX pBssidList;
    PNDIS_WLAN_BSSID_EX pBssid;
    PWLAN_AVAILABLE_NETWORK_LIST pNetworkList;
    PWLAN_AVAILABLE_NETWORK pNetwork;
    NDIS_802_11_SSID CurrentSsid;
    DOT11_AUTH_ALGORITHM Auth;
    DOT11_CIPHER_ALGORITHM Cipher;
    DOT11_PHY_TYPE PhyType;
    WLAN_SIGNAL_QUALITY Quality;
    BOOL bSecurity, bConnected;
    DWORD dwListSize, dwResult, i, j;
    ULONG Index;

    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    dwResult = WlanSupGetBssidList(pInterfaceGuid, &pBssidList, &dwListSize);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    bConnected = (WlanSupGetAssociation(pInterfaceGuid, &CurrentSsid) == ERROR_SUCCESS);

    pNetworkList = midl_user_allocate(FIELD_OFFSET(WLAN_AVAILABLE_NETWORK_LIST,
                                                   Network[max(pBssidList->NumberOfItems, 1)]));
    if (!pNetworkList)
    {
        HeapFree(GetProcessHeap(), 0, pBssidList);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    /* One entry per SSID, BSS type and security, as on Windows */
    for (pBssid = WlanSvcNextBssid(pBssidList, dwListSize, NULL, &Index);
         pBssid != NULL;
         pBssid = WlanSvcNextBssid(pBssidList, dwListSize, pBssid, &Index))
    {
        /* Hidden networks only show up with a profile */
        if (pBssid->Ssid.SsidLength == 0 || pBssid->Ssid.SsidLength > DOT11_SSID_MAX_LENGTH)
            continue;

        WlanSvcGetBssidSecurity(pBssid, &bSecurity, &Auth, &Cipher);
        PhyType = WlanSvcGetBssidPhyType(pBssid);
        Quality = WlanSvcRssiToQuality(pBssid->Rssi);

        for (i = 0; i < pNetworkList->dwNumberOfItems; i++)
        {
            pNetwork = &pNetworkList->Network[i];
            if (WlanSvcSameSsid(&pBssid->Ssid, &pNetwork->dot11Ssid) &&
                pNetwork->dot11BssType == WlanSvcGetBssType(pBssid) &&
                pNetwork->bSecurityEnabled == bSecurity &&
                pNetwork->dot11DefaultAuthAlgorithm == Auth &&
                pNetwork->dot11DefaultCipherAlgorithm == Cipher)
            {
                break;
            }
        }

        pNetwork = &pNetworkList->Network[i];
        if (i == pNetworkList->dwNumberOfItems)
        {
            pNetworkList->dwNumberOfItems++;
            pNetwork->dot11Ssid.uSSIDLength = pBssid->Ssid.SsidLength;
            CopyMemory(pNetwork->dot11Ssid.ucSSID, pBssid->Ssid.Ssid, pBssid->Ssid.SsidLength);
            pNetwork->dot11BssType = WlanSvcGetBssType(pBssid);
            pNetwork->bNetworkConnectable = TRUE;
            pNetwork->bSecurityEnabled = bSecurity;
            pNetwork->dot11DefaultAuthAlgorithm = Auth;
            pNetwork->dot11DefaultCipherAlgorithm = Cipher;
            if (bConnected && WlanSvcSameSsid(&CurrentSsid, &pNetwork->dot11Ssid))
                pNetwork->dwFlags |= WLAN_AVAILABLE_NETWORK_CONNECTED;
        }

        pNetwork->uNumberOfBssids++;
        if (Quality > pNetwork->wlanSignalQuality)
            pNetwork->wlanSignalQuality = Quality;

        for (j = 0; j < pNetwork->uNumberOfPhyTypes; j++)
        {
            if (pNetwork->dot11PhyTypes[j] == PhyType)
                break;
        }
        if (j == pNetwork->uNumberOfPhyTypes)
        {
            if (j < ARRAYSIZE(pNetwork->dot11PhyTypes))
                pNetwork->dot11PhyTypes[pNetwork->uNumberOfPhyTypes++] = PhyType;
            else
                pNetwork->bMorePhyTypes = TRUE;
        }
    }

    HeapFree(GetProcessHeap(), 0, pBssidList);

    WlanSvcMarkProfileNetworks(pInterfaceGuid, pNetworkList);

    *ppAvailableNetworkList = pNetworkList;
    return ERROR_SUCCESS;
}

static
VOID
WlanSvcFillBssEntry(PWLAN_BSS_ENTRY pEntry,
                    PNDIS_WLAN_BSSID_EX pBssid,
                    ULONGLONG ullHostTimestamp)
{
    PNDIS_802_11_FIXED_IEs pFixed;
    PUCHAR pIEs;
    ULONG IELength, RateCount, i;
    UCHAR Rate;

    pEntry->dot11Ssid.uSSIDLength = min(pBssid->Ssid.SsidLength, DOT11_SSID_MAX_LENGTH);
    CopyMemory(pEntry->dot11Ssid.ucSSID, pBssid->Ssid.Ssid, pEntry->dot11Ssid.uSSIDLength);
    pEntry->uPhyId = 0;
    CopyMemory(pEntry->dot11Bssid, pBssid->MacAddress, sizeof(pEntry->dot11Bssid));
    pEntry->dot11BssType = WlanSvcGetBssType(pBssid);
    pEntry->dot11BssPhyType = WlanSvcGetBssidPhyType(pBssid);
    pEntry->lRssi = pBssid->Rssi;
    pEntry->uLinkQuality = WlanSvcRssiToQuality(pBssid->Rssi);
    pEntry->bInRegDomain = TRUE;
    pEntry->usBeaconPeriod = (USHORT)pBssid->Configuration.BeaconPeriod;
    pEntry->ullHostTimestamp = ullHostTimestamp;
    /* NDIS reports the channel center frequency in kHz, as WLAN does */
    pEntry->ulChCenterFrequency = pBssid->Configuration.DSConfig;

    /* Rates in 500 kbps units, the top bit marks the basic rates */
    RateCount = 0;
    for (i = 0; i < NDIS_802_11_LENGTH_RATES_EX; i++)
    {
        if (pBssid->Length < FIELD_OFFSET(NDIS_WLAN_BSSID_EX, SupportedRates) + i + 1)
            break;
        Rate = pBssid->SupportedRates[i];
        if (Rate == 0)
            break;
        pEntry->wlanRateSet.usRateSet[RateCount++] = (Rate & 0x7F) | ((Rate & 0x80) ? 0x8000 : 0);
    }
    pEntry->wlanRateSet.uRateSetLength = RateCount * sizeof(USHORT);

    if (WlanSvcGetBssidIEs(pBssid, &pFixed, &pIEs, &IELength))
    {
        CopyMemory(&pEntry->ullTimestamp, pFixed->Timestamp, sizeof(pEntry->ullTimestamp));
        pEntry->usCapabilityInformation = pFixed->Capabilities;
        if (pFixed->BeaconInterval)
            pEntry->usBeaconPeriod = pFixed->BeaconInterval;
    }
}

DWORD _RpcGetNetworkBssList(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    PDOT11_SSID pDot11Ssid,
    short dot11BssType,
    DWORD bSecurityEnabled,
    LPDWORD dwBssListSize,
    LPBYTE *ppWlanBssList)
{
    PNDIS_802_11_BSSID_LIST_EX pBssidList;
    PNDIS_WLAN_BSSID_EX pBssid;
    PNDIS_802_11_FIXED_IEs pFixed;
    PWLAN_BSS_LIST pBssList = NULL;
    PWLAN_BSS_ENTRY pEntry;
    DOT11_AUTH_ALGORITHM Auth;
    DOT11_CIPHER_ALGORITHM Cipher;
    BOOL bSecurity;
    PUCHAR pIEs, pIeData = NULL;
    ULONG IELength, Index;
    DWORD dwListSize, dwCount = 0, dwIeSize = 0, dwTotalSize = 0, dwResult;
    ULONGLONG ullNow;
    FILETIME Now;
    int Pass;

    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (dot11BssType != dot11_BSS_type_infrastructure &&
        dot11BssType != dot11_BSS_type_independent &&
        dot11BssType != dot11_BSS_type_any)
    {
        return ERROR_INVALID_PARAMETER;
    }

    if (pDot11Ssid && pDot11Ssid->uSSIDLength > DOT11_SSID_MAX_LENGTH)
        return ERROR_INVALID_PARAMETER;

    dwResult = WlanSupGetBssidList(pInterfaceGuid, &pBssidList, &dwListSize);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    GetSystemTimeAsFileTime(&Now);
    ullNow = ((ULONGLONG)Now.dwHighDateTime << 32) | Now.dwLowDateTime;

    /* The first pass counts, the second one fills. The entries come first,
     * the IEs of all entries after them, ulIeOffset counts from the entry */
    for (Pass = 0; Pass < 2; Pass++)
    {
        if (Pass == 1)
        {
            dwTotalSize = FIELD_OFFSET(WLAN_BSS_LIST, wlanBssEntries[dwCount]) + dwIeSize;
            dwTotalSize = max(dwTotalSize, sizeof(WLAN_BSS_LIST));
            pBssList = midl_user_allocate(dwTotalSize);
            if (!pBssList)
            {
                HeapFree(GetProcessHeap(), 0, pBssidList);
                return ERROR_NOT_ENOUGH_MEMORY;
            }
            pBssList->dwTotalSize = dwTotalSize;
            pIeData = (PUCHAR)&pBssList->wlanBssEntries[dwCount];
        }

        for (pBssid = WlanSvcNextBssid(pBssidList, dwListSize, NULL, &Index);
             pBssid != NULL;
             pBssid = WlanSvcNextBssid(pBssidList, dwListSize, pBssid, &Index))
        {
            if (dot11BssType != dot11_BSS_type_any &&
                WlanSvcGetBssType(pBssid) != (DOT11_BSS_TYPE)dot11BssType)
            {
                continue;
            }

            /* The security only filters together with an SSID */
            if (pDot11Ssid)
            {
                if (!WlanSvcSameSsid(&pBssid->Ssid, pDot11Ssid))
                    continue;

                WlanSvcGetBssidSecurity(pBssid, &bSecurity, &Auth, &Cipher);
                if (!bSecurity != !bSecurityEnabled)
                    continue;
            }

            if (!WlanSvcGetBssidIEs(pBssid, &pFixed, &pIEs, &IELength))
                IELength = 0;

            if (Pass == 0)
            {
                dwCount++;
                dwIeSize += IELength;
                continue;
            }

            pEntry = &pBssList->wlanBssEntries[pBssList->dwNumberOfItems++];
            WlanSvcFillBssEntry(pEntry, pBssid, ullNow);
            if (IELength)
            {
                CopyMemory(pIeData, pIEs, IELength);
                pEntry->ulIeOffset = (ULONG)(pIeData - (PUCHAR)pEntry);
                pEntry->ulIeSize = IELength;
                pIeData += IELength;
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, pBssidList);

    *dwBssListSize = dwTotalSize;
    *ppWlanBssList = (LPBYTE)pBssList;
    return ERROR_SUCCESS;
}

DWORD _RpcConnect(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    const PWLAN_CONNECTION_PARAMETERS *pConnectionParameters)
{
    const WLAN_CONNECTION_PARAMETERS *pParameters;
    WLANSUP_CONNECT Connect;
    CHAR szName[WLAN_MAX_NAME_LENGTH * 3];
    DWORD dwResult;

    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (!pConnectionParameters || !*pConnectionParameters)
        return ERROR_INVALID_PARAMETER;
    pParameters = *pConnectionParameters;

    if (pParameters->dot11BssType != dot11_BSS_type_infrastructure &&
        pParameters->dot11BssType != dot11_BSS_type_independent)
    {
        return ERROR_INVALID_PARAMETER;
    }

    ZeroMemory(&Connect, sizeof(Connect));
    Connect.bAdhoc = (pParameters->dot11BssType == dot11_BSS_type_independent);

    switch (pParameters->wlanConnectionMode)
    {
        case wlan_connection_mode_profile:
            if (!pParameters->strProfile)
                return ERROR_INVALID_PARAMETER;

            /* A profile of the profile store */
            dwResult = WlanSupConnectProfile(pInterfaceGuid, pParameters->strProfile);
            if (dwResult != ERROR_NOT_FOUND)
                return dwResult;

            /* Or a network of the wpa_supplicant configuration file */
            if (!WideCharToMultiByte(CP_UTF8, 0, pParameters->strProfile, -1, szName, sizeof(szName), NULL, NULL))
                return ERROR_INVALID_PARAMETER;
            lstrcpynW(Connect.ProfileName, pParameters->strProfile, ARRAYSIZE(Connect.ProfileName));
            Connect.Security = WlanSupSecurityConfigured;
            Connect.pszNetworkName = szName;
            break;

        case wlan_connection_mode_temporary_profile:
            if (!pParameters->strProfile)
                return ERROR_INVALID_PARAMETER;
            dwResult = WlanSvcParseProfileXml(pParameters->strProfile, &Connect);
            if (dwResult != ERROR_SUCCESS)
            {
                SecureZeroMemory(&Connect, sizeof(Connect));
                return dwResult;
            }
            break;

        case wlan_connection_mode_discovery_secure:
        case wlan_connection_mode_discovery_unsecure:
            if (!pParameters->pDot11Ssid ||
                pParameters->pDot11Ssid->uSSIDLength == 0 ||
                pParameters->pDot11Ssid->uSSIDLength > DOT11_SSID_MAX_LENGTH)
            {
                return ERROR_INVALID_PARAMETER;
            }

            if (pParameters->wlanConnectionMode == wlan_connection_mode_discovery_unsecure)
            {
                Connect.Security = WlanSupSecurityOpen;
                Connect.SsidLength = pParameters->pDot11Ssid->uSSIDLength;
                CopyMemory(Connect.Ssid, pParameters->pDot11Ssid->ucSSID, Connect.SsidLength);
            }
            else
            {
                /* The key has to come from the configuration file */
                CopyMemory(szName, pParameters->pDot11Ssid->ucSSID, pParameters->pDot11Ssid->uSSIDLength);
                szName[pParameters->pDot11Ssid->uSSIDLength] = '\0';
                Connect.Security = WlanSupSecurityConfigured;
                Connect.pszNetworkName = szName;
            }
            break;

        default:
            return ERROR_INVALID_PARAMETER;
    }

    /* Like on Windows the connection is made in the background */
    dwResult = WlanSupConnect(pInterfaceGuid, &Connect);
    SecureZeroMemory(&Connect, sizeof(Connect));
    return dwResult;
}

DWORD _RpcDisconnect(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGUID)
{
    if (!WlanSvcGetHandleEntry(hClientHandle))
        return ERROR_INVALID_HANDLE;

    return WlanSupDisconnect(pInterfaceGUID);
}

DWORD _RpcRegisterNotification(
    WLANSVC_RPC_HANDLE hClientHandle,
    DWORD arg_2,
    LPDWORD pdwPrevNotifSource)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    lpWlanSvcHandle = WlanSvcGetClientHandle(hClientHandle);
    if (!lpWlanSvcHandle)
        return ERROR_INVALID_HANDLE;

    /* arg_2 is the notification source */
    EnterCriticalSection(&WlanSvcHandleLock);
    *pdwPrevNotifSource = lpWlanSvcHandle->dwNotifSource;
    lpWlanSvcHandle->dwNotifSource = arg_2 & WLAN_NOTIFICATION_SOURCE_ALL;
    if (!lpWlanSvcHandle->dwNotifSource && lpWlanSvcHandle->pNotificationHandle)
        WlanSvcFlushNotifications(lpWlanSvcHandle->pNotificationHandle);
    LeaveCriticalSection(&WlanSvcHandleLock);

    return ERROR_SUCCESS;
}

/* Called on the notification handle, waits for the next notification.
 * ERROR_TIMEOUT: none came, the client calls again */
DWORD _RpcAsyncGetNotification(
    WLANSVC_RPC_HANDLE hClientHandle,
    PWLAN_NOTIFICATION_DATA *NotificationData)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    *NotificationData = NULL;

    lpWlanSvcHandle = WlanSvcGetHandleEntry(hClientHandle);
    if (!lpWlanSvcHandle || !lpWlanSvcHandle->bNotificationHandle)
        return ERROR_INVALID_HANDLE;

    return WlanSvcGetNotification(lpWlanSvcHandle, NotificationData);
}

DWORD _RpcSetProfileEapUserData(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    EAP_METHOD_TYPE MethodType,
    DWORD dwFlags,
    DWORD dwEapUserDataSize,
    LPBYTE pbEapUserData)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetProfile(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    DWORD dwFlags,
    wchar_t *strProfileXml,
    wchar_t *strAllUserProfileSecurity,
    BOOL bOverwrite,
    LPDWORD pdwReasonCode)
{
    PWLANSUP_INTERFACE_INFO pInterfaces;
    DWORD dwCount, dwResult, i;

    *pdwReasonCode = WLAN_REASON_CODE_SUCCESS;

    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    /* Only all user profiles, no group policy profiles */
    if (dwFlags & (WLAN_PROFILE_GROUP_POLICY | WLAN_PROFILE_USER))
        return ERROR_NOT_SUPPORTED;

    if (!strProfileXml)
        return ERROR_INVALID_PARAMETER;

    /* Profiles are for existing interfaces */
    dwResult = WlanSupEnumInterfaces(&pInterfaces, &dwCount);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;
    for (i = 0; i < dwCount; i++)
    {
        if (IsEqualGUID(&pInterfaces[i].Guid, pInterfaceGuid))
            break;
    }
    HeapFree(GetProcessHeap(), 0, pInterfaces);
    if (i == dwCount)
        return ERROR_NOT_FOUND;

    return WlanSvcStoreSetProfile(pInterfaceGuid, strProfileXml, bOverwrite, pdwReasonCode);
}

DWORD _RpcGetProfile(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    wchar_t **pstrProfileXml,
    LPDWORD pdwFlags,
    LPDWORD pdwGrantedAccess)
{
    BOOL bAdmin;
    BOOL bPlainTextKey;

    *pstrProfileXml = NULL;

    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (!strProfileName)
        return ERROR_INVALID_PARAMETER;

    /* The key is protected unless an administrator asks for it */
    bAdmin = WlanSvcIsCallerAdmin();
    bPlainTextKey = bAdmin && (*pdwFlags & WLAN_PROFILE_GET_PLAINTEXT_KEY);

    /* An all user profile */
    *pdwFlags = 0;
    if (pdwGrantedAccess)
    {
        *pdwGrantedAccess = bAdmin ? (WLAN_READ_ACCESS | WLAN_EXECUTE_ACCESS | WLAN_WRITE_ACCESS) :
                                     (WLAN_READ_ACCESS | WLAN_EXECUTE_ACCESS);
    }

    return WlanSvcStoreGetProfile(pInterfaceGuid, strProfileName, bPlainTextKey, pstrProfileXml);
}

DWORD _RpcDeleteProfile(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    const wchar_t *strProfileName)
{
    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (!strProfileName)
        return ERROR_INVALID_PARAMETER;

    return WlanSvcStoreDeleteProfile(pInterfaceGuid, strProfileName);
}

DWORD _RpcRenameProfile(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    const wchar_t *strOldProfileName,
    const wchar_t *strNewProfileName)
{
    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (!strOldProfileName || !strNewProfileName)
        return ERROR_INVALID_PARAMETER;

    return WlanSvcStoreRenameProfile(pInterfaceGuid, strOldProfileName, strNewProfileName);
}

DWORD _RpcSetProfileList(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    DWORD dwItems,
    WLANSVC_PROFILE_NAME *strProfileNames)
{
    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (dwItems == 0 || !strProfileNames)
        return ERROR_INVALID_PARAMETER;

    return WlanSvcStoreSetList(pInterfaceGuid, dwItems, (PCWSTR *)strProfileNames);
}

DWORD _RpcGetProfileList(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    PWLAN_PROFILE_INFO_LIST *ppProfileList)
{
    *ppProfileList = NULL;

    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    return WlanSvcStoreGetList(pInterfaceGuid, ppProfileList);
}

DWORD _RpcSetProfilePosition(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    DWORD dwPosition)
{
    if (!WlanSvcGetClientHandle(hClientHandle))
        return ERROR_INVALID_HANDLE;

    if (!strProfileName)
        return ERROR_INVALID_PARAMETER;

    return WlanSvcStoreSetPosition(pInterfaceGuid, strProfileName, dwPosition);
}

DWORD _RpcSetProfileCustomUserData(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    DWORD dwDataSize,
    LPBYTE pData)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcGetProfileCustomUserData(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    LPDWORD dwDataSize,
    LPBYTE *pData)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetFilterList(
    WLANSVC_RPC_HANDLE hClientHandle,
    short wlanFilterListType,
    PDOT11_NETWORK_LIST pNetworkList)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcGetFilterList(
    WLANSVC_RPC_HANDLE hClientHandle,
    short wlanFilterListType,
    PDOT11_NETWORK_LIST *pNetworkList)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetPsdIEDataList(
    WLANSVC_RPC_HANDLE hClientHandle,
    wchar_t *strFormat,
    DWORD dwDataListSize,
    LPBYTE pPsdIEDataList)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSaveTemporaryProfile(
    WLANSVC_RPC_HANDLE hClientHandle,
    const GUID *pInterfaceGuid,
    wchar_t *strProfileName,
    wchar_t *strAllUserProfileSecurity,
    DWORD dwFlags,
    BOOL bOverWrite)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcIsUIRequestPending(
    wchar_t *arg_1,
    const GUID *pInterfaceGuid,
    struct_C *arg_3,
    LPDWORD arg_4)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetUIForwardingNetworkList(
    wchar_t *arg_1,
    GUID *arg_2,
    DWORD dwSize,
    GUID *arg_4)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcIsNetworkSuppressed(
    wchar_t *arg_1,
    DWORD arg_2,
    const GUID *pInterfaceGuid,
    LPDWORD arg_4)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcRemoveUIForwardingNetworkList(
    wchar_t *arg_1,
    const GUID *pInterfaceGuid)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcQueryExtUIRequest(
    wchar_t *arg_1,
    GUID *arg_2,
    GUID *arg_3,
    short arg_4,
    GUID *pInterfaceGuid,
    struct_C **arg_6)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcUIResponse(
    wchar_t *arg_1,
    struct_C *arg_2,
    struct_D *arg_3)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcGetProfileKeyInfo(
    wchar_t *arg_1,
    DWORD arg_2,
    const GUID *pInterfaceGuid,
    wchar_t *arg_4,
    DWORD arg_5,
    LPDWORD arg_6,
    char *arg_7,
    LPDWORD arg_8)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcAsyncDoPlap(
    wchar_t *arg_1,
    const GUID *pInterfaceGuid,
    wchar_t *arg_3,
    DWORD dwSize,
    struct_E arg_5[])
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcQueryPlapCredentials(
    wchar_t *arg_1,
    LPDWORD dwSize,
    struct_E **arg_3,
    wchar_t **arg_4,
    GUID *pInterfaceGuid,
    LPDWORD arg_6,
    LPDWORD arg_7,
    LPDWORD arg_8,
    LPDWORD arg_9)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcCancelPlap(
    wchar_t *arg_1,
    const GUID *pInterfaceGuid)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcSetSecuritySettings(
    WLANSVC_RPC_HANDLE hClientHandle,
    WLAN_SECURABLE_OBJECT SecurableObject,
    const wchar_t *strModifiedSDDL)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

DWORD _RpcGetSecuritySettings(
    WLANSVC_RPC_HANDLE hClientHandle,
    WLAN_SECURABLE_OBJECT SecurableObject,
    WLAN_OPCODE_VALUE_TYPE *pValueType,
    wchar_t **pstrCurrentSDDL,
    LPDWORD pdwGrantedAccess)
{
    UNIMPLEMENTED;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

void __RPC_FAR * __RPC_USER midl_user_allocate(SIZE_T len)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, len);
}


void __RPC_USER midl_user_free(void __RPC_FAR * ptr)
{
    HeapFree(GetProcessHeap(), 0, ptr);
}


/* The client went away without closing the handle */
void __RPC_USER WLANSVC_RPC_HANDLE_rundown(WLANSVC_RPC_HANDLE hClientHandle)
{
    PWLANSVCHANDLE lpWlanSvcHandle;

    lpWlanSvcHandle = WlanSvcGetHandleEntry(hClientHandle);
    if (lpWlanSvcHandle)
        WlanSvcFreeHandle(lpWlanSvcHandle);
}


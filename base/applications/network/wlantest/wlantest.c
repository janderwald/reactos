/*
 * PROJECT:     ReactOS WLAN test tool
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Saves WPA2-PSK networks and connects to them with the WLAN API
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <windef.h>
#include <winbase.h>
#include <winnls.h>
#include <wlanapi.h>

#define PROFILE_XML_SIZE 8192

static HANDLE hClient;
static GUID InterfaceGuid;
static HANDLE hEvent;
static DWORD dwWaitSource;
static DWORD dwWaitCode;
static WLAN_REASON_CODE LastReason;

static
VOID
Usage(VOID)
{
    wprintf(L"Usage: wlantest [-i <interface number>] <command>\n"
            L"\n"
            L"  list                             interfaces\n"
            L"  scan                             scans and lists the networks\n"
            L"  add <ssid> <passphrase> [manual] saves a WPA2-PSK (AES) profile,\n"
            L"                                   the passphrase may be 64 hex digits\n"
            L"  profiles                         lists the profiles\n"
            L"  show <profile> [plain]           shows the profile XML\n"
            L"  delete <profile>                 deletes a profile\n"
            L"  connect <profile>                connects and waits for the result\n"
            L"  disconnect                       disconnects\n"
            L"  watch                            prints notifications until Ctrl+C\n");
}

static
PCWSTR
StateName(WLAN_INTERFACE_STATE State)
{
    switch (State)
    {
        case wlan_interface_state_not_ready: return L"not ready";
        case wlan_interface_state_connected: return L"connected";
        case wlan_interface_state_ad_hoc_network_formed: return L"ad hoc network formed";
        case wlan_interface_state_disconnecting: return L"disconnecting";
        case wlan_interface_state_disconnected: return L"disconnected";
        case wlan_interface_state_associating: return L"associating";
        case wlan_interface_state_discovering: return L"discovering";
        case wlan_interface_state_authenticating: return L"authenticating";
        default: return L"?";
    }
}

static
PCWSTR
AcmName(DWORD Code)
{
    switch (Code)
    {
        case wlan_notification_acm_scan_complete: return L"scan complete";
        case wlan_notification_acm_scan_fail: return L"scan fail";
        case wlan_notification_acm_connection_start: return L"connection start";
        case wlan_notification_acm_connection_complete: return L"connection complete";
        case wlan_notification_acm_connection_attempt_fail: return L"connection attempt fail";
        case wlan_notification_acm_interface_arrival: return L"interface arrival";
        case wlan_notification_acm_interface_removal: return L"interface removal";
        case wlan_notification_acm_profile_change: return L"profile change";
        case wlan_notification_acm_profile_name_change: return L"profile name change";
        case wlan_notification_acm_disconnecting: return L"disconnecting";
        case wlan_notification_acm_disconnected: return L"disconnected";
        default: return NULL;
    }
}

static
PCWSTR
MsmName(DWORD Code)
{
    switch (Code)
    {
        case wlan_notification_msm_associating: return L"associating";
        case wlan_notification_msm_associated: return L"associated";
        case wlan_notification_msm_authenticating: return L"authenticating";
        case wlan_notification_msm_connected: return L"connected";
        case wlan_notification_msm_disconnected: return L"disconnected";
        default: return NULL;
    }
}

static
VOID
PrintSsid(const DOT11_SSID *pSsid)
{
    ULONG i;

    for (i = 0; i < pSsid->uSSIDLength && i < DOT11_SSID_MAX_LENGTH; i++)
    {
        if (pSsid->ucSSID[i] >= 0x20 && pSsid->ucSSID[i] < 0x7F)
            wprintf(L"%c", pSsid->ucSSID[i]);
        else
            wprintf(L"\\x%02X", pSsid->ucSSID[i]);
    }
}

static
VOID
WINAPI
NotificationCallback(PWLAN_NOTIFICATION_DATA pData,
                     PVOID pContext)
{
    PWLAN_CONNECTION_NOTIFICATION_DATA pConnection = NULL;
    WLAN_REASON_CODE Reason = WLAN_REASON_CODE_SUCCESS;
    PCWSTR pszName;

    if (pData->NotificationSource == WLAN_NOTIFICATION_SOURCE_ACM)
    {
        pszName = AcmName(pData->NotificationCode);
        wprintf(L"  [ACM] %s (%lu)", pszName ? pszName : L"?", pData->NotificationCode);

        if ((pData->NotificationCode == wlan_notification_acm_connection_start ||
             pData->NotificationCode == wlan_notification_acm_connection_complete ||
             pData->NotificationCode == wlan_notification_acm_connection_attempt_fail ||
             pData->NotificationCode == wlan_notification_acm_disconnected) &&
            pData->dwDataSize >= FIELD_OFFSET(WLAN_CONNECTION_NOTIFICATION_DATA, strProfileXml))
        {
            pConnection = pData->pData;
            Reason = pConnection->wlanReasonCode;
            wprintf(L" profile '%s' ssid '", pConnection->strProfileName);
            PrintSsid(&pConnection->dot11Ssid);
            wprintf(L"' reason 0x%lX", Reason);
        }
        else if (pData->NotificationCode == wlan_notification_acm_scan_fail &&
                 pData->dwDataSize >= sizeof(WLAN_REASON_CODE))
        {
            Reason = *(PWLAN_REASON_CODE)pData->pData;
            wprintf(L" reason 0x%lX", Reason);
        }
        wprintf(L"\n");
    }
    else if (pData->NotificationSource == WLAN_NOTIFICATION_SOURCE_MSM)
    {
        pszName = MsmName(pData->NotificationCode);
        wprintf(L"  [MSM] %s (%lu)\n", pszName ? pszName : L"?", pData->NotificationCode);
    }
    else
    {
        wprintf(L"  [0x%lX] %lu\n", pData->NotificationSource, pData->NotificationCode);
    }

    if (pData->NotificationSource == dwWaitSource && pData->NotificationCode == dwWaitCode)
    {
        LastReason = Reason;
        SetEvent(hEvent);
    }
}

/* Waits for a notification registered before the call that causes it */
static
BOOL
WaitForNotification(DWORD dwTimeout)
{
    return WaitForSingleObject(hEvent, dwTimeout) == WAIT_OBJECT_0;
}

static
VOID
ExpectNotification(DWORD dwSource,
                   DWORD dwCode)
{
    ResetEvent(hEvent);
    LastReason = WLAN_REASON_CODE_SUCCESS;
    dwWaitSource = dwSource;
    dwWaitCode = dwCode;
}

static
DWORD
SelectInterface(DWORD dwNumber,
                BOOL bPrint)
{
    PWLAN_INTERFACE_INFO_LIST pList = NULL;
    DWORD dwResult, i;

    dwResult = WlanEnumInterfaces(hClient, NULL, &pList);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanEnumInterfaces failed: %lu\n", dwResult);
        return dwResult;
    }

    if (bPrint)
    {
        for (i = 0; i < pList->dwNumberOfItems; i++)
        {
            WCHAR szGuid[40];

            _snwprintf(szGuid, ARRAYSIZE(szGuid),
                       L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                       pList->InterfaceInfo[i].InterfaceGuid.Data1,
                       pList->InterfaceInfo[i].InterfaceGuid.Data2,
                       pList->InterfaceInfo[i].InterfaceGuid.Data3,
                       pList->InterfaceInfo[i].InterfaceGuid.Data4[0], pList->InterfaceInfo[i].InterfaceGuid.Data4[1],
                       pList->InterfaceInfo[i].InterfaceGuid.Data4[2], pList->InterfaceInfo[i].InterfaceGuid.Data4[3],
                       pList->InterfaceInfo[i].InterfaceGuid.Data4[4], pList->InterfaceInfo[i].InterfaceGuid.Data4[5],
                       pList->InterfaceInfo[i].InterfaceGuid.Data4[6], pList->InterfaceInfo[i].InterfaceGuid.Data4[7]);
            szGuid[ARRAYSIZE(szGuid) - 1] = UNICODE_NULL;

            wprintf(L"%lu: %s\n   %s, %s\n",
                    i, pList->InterfaceInfo[i].strInterfaceDescription, szGuid,
                    StateName(pList->InterfaceInfo[i].isState));
        }
    }

    if (dwNumber >= pList->dwNumberOfItems)
    {
        if (pList->dwNumberOfItems == 0)
            wprintf(L"No WLAN interface. Is wlansvc running and wpa_supplicant.exe stopped?\n");
        else
            wprintf(L"There is no interface %lu\n", dwNumber);
        WlanFreeMemory(pList);
        return ERROR_NOT_FOUND;
    }

    InterfaceGuid = pList->InterfaceInfo[dwNumber].InterfaceGuid;
    WlanFreeMemory(pList);
    return ERROR_SUCCESS;
}

static
PCWSTR
AuthName(DOT11_AUTH_ALGORITHM Auth)
{
    switch (Auth)
    {
        case DOT11_AUTH_ALGO_80211_OPEN: return L"open";
        case DOT11_AUTH_ALGO_80211_SHARED_KEY: return L"shared";
        case DOT11_AUTH_ALGO_WPA: return L"WPA";
        case DOT11_AUTH_ALGO_WPA_PSK: return L"WPA-PSK";
        case DOT11_AUTH_ALGO_RSNA: return L"WPA2";
        case DOT11_AUTH_ALGO_RSNA_PSK: return L"WPA2-PSK";
        default: return L"?";
    }
}

static
DWORD
DoScan(VOID)
{
    PWLAN_AVAILABLE_NETWORK_LIST pList = NULL;
    DWORD dwResult, i;

    ExpectNotification(WLAN_NOTIFICATION_SOURCE_ACM, wlan_notification_acm_scan_complete);

    dwResult = WlanScan(hClient, &InterfaceGuid, NULL, NULL, NULL);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanScan failed: %lu\n", dwResult);
        return dwResult;
    }

    wprintf(L"Scanning...\n");
    if (!WaitForNotification(15 * 1000))
        wprintf(L"No scan complete notification, listing the last results\n");

    dwResult = WlanGetAvailableNetworkList(hClient, &InterfaceGuid, 0, NULL, &pList);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanGetAvailableNetworkList failed: %lu\n", dwResult);
        return dwResult;
    }

    wprintf(L"%lu networks\n", pList->dwNumberOfItems);
    for (i = 0; i < pList->dwNumberOfItems; i++)
    {
        PWLAN_AVAILABLE_NETWORK pNetwork = &pList->Network[i];

        wprintf(L"%3lu%% %-8s ", pNetwork->wlanSignalQuality, AuthName(pNetwork->dot11DefaultAuthAlgorithm));
        PrintSsid(&pNetwork->dot11Ssid);
        if (pNetwork->dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE)
            wprintf(L"  [profile %s]", pNetwork->strProfileName);
        if (pNetwork->dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED)
            wprintf(L"  [connected]");
        wprintf(L"\n");
    }

    WlanFreeMemory(pList);
    return ERROR_SUCCESS;
}

/* Appends the text with the XML characters escaped */
static
VOID
AppendEscaped(PWSTR pszXml,
              size_t cchXml,
              PCWSTR pszText)
{
    size_t Length = wcslen(pszXml);
    PCWSTR pszEntity;
    WCHAR szChar[2];

    for (; *pszText; pszText++)
    {
        switch (*pszText)
        {
            case L'&': pszEntity = L"&amp;"; break;
            case L'<': pszEntity = L"&lt;"; break;
            case L'>': pszEntity = L"&gt;"; break;
            case L'"': pszEntity = L"&quot;"; break;
            case L'\'': pszEntity = L"&apos;"; break;
            default:
                szChar[0] = *pszText;
                szChar[1] = UNICODE_NULL;
                pszEntity = szChar;
                break;
        }

        if (Length + wcslen(pszEntity) + 1 > cchXml)
            return;
        wcscpy(pszXml + Length, pszEntity);
        Length += wcslen(pszEntity);
    }
}

static
VOID
Append(PWSTR pszXml,
       size_t cchXml,
       PCWSTR pszText)
{
    size_t Length = wcslen(pszXml);

    if (Length + wcslen(pszText) + 1 <= cchXml)
        wcscpy(pszXml + Length, pszText);
}

static
BOOL
IsHexKey(PCWSTR pszKey)
{
    size_t i;

    if (wcslen(pszKey) != 64)
        return FALSE;

    for (i = 0; i < 64; i++)
    {
        if (!iswxdigit(pszKey[i]))
            return FALSE;
    }

    return TRUE;
}

static
DWORD
DoAdd(PCWSTR pszSsid,
      PCWSTR pszKey,
      BOOL bManual)
{
    CHAR szSsid[DOT11_SSID_MAX_LENGTH * 2];
    WCHAR szHex[2 * DOT11_SSID_MAX_LENGTH + 1];
    PWSTR pszXml;
    DWORD dwResult, dwReason = 0;
    int SsidLength, i;
    size_t KeyLength = wcslen(pszKey);

    /* The SSID goes on the air as UTF-8 */
    SsidLength = WideCharToMultiByte(CP_UTF8, 0, pszSsid, -1, szSsid, sizeof(szSsid), NULL, NULL) - 1;
    if (SsidLength < 1 || SsidLength > DOT11_SSID_MAX_LENGTH)
    {
        wprintf(L"The SSID must have 1 to 32 bytes\n");
        return ERROR_INVALID_PARAMETER;
    }

    if ((KeyLength < 8 || KeyLength > 63) && !IsHexKey(pszKey))
    {
        wprintf(L"The passphrase must have 8 to 63 characters or be 64 hex digits\n");
        return ERROR_INVALID_PARAMETER;
    }

    for (i = 0; i < SsidLength; i++)
        _snwprintf(szHex + 2 * i, 3, L"%02X", (UCHAR)szSsid[i]);
    szHex[2 * SsidLength] = UNICODE_NULL;

    pszXml = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, PROFILE_XML_SIZE * sizeof(WCHAR));
    if (!pszXml)
        return ERROR_NOT_ENOUGH_MEMORY;

    /* The profile name is the SSID, as Windows does it */
    Append(pszXml, PROFILE_XML_SIZE,
           L"<?xml version=\"1.0\"?>\r\n"
           L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\r\n"
           L"\t<name>");
    AppendEscaped(pszXml, PROFILE_XML_SIZE, pszSsid);
    Append(pszXml, PROFILE_XML_SIZE,
           L"</name>\r\n"
           L"\t<SSIDConfig>\r\n"
           L"\t\t<SSID>\r\n"
           L"\t\t\t<hex>");
    Append(pszXml, PROFILE_XML_SIZE, szHex);
    Append(pszXml, PROFILE_XML_SIZE,
           L"</hex>\r\n"
           L"\t\t\t<name>");
    AppendEscaped(pszXml, PROFILE_XML_SIZE, pszSsid);
    Append(pszXml, PROFILE_XML_SIZE,
           L"</name>\r\n"
           L"\t\t</SSID>\r\n"
           L"\t</SSIDConfig>\r\n"
           L"\t<connectionType>ESS</connectionType>\r\n"
           L"\t<connectionMode>");
    Append(pszXml, PROFILE_XML_SIZE, bManual ? L"manual" : L"auto");
    Append(pszXml, PROFILE_XML_SIZE,
           L"</connectionMode>\r\n"
           L"\t<MSM>\r\n"
           L"\t\t<security>\r\n"
           L"\t\t\t<authEncryption>\r\n"
           L"\t\t\t\t<authentication>WPA2PSK</authentication>\r\n"
           L"\t\t\t\t<encryption>AES</encryption>\r\n"
           L"\t\t\t\t<useOneX>false</useOneX>\r\n"
           L"\t\t\t</authEncryption>\r\n"
           L"\t\t\t<sharedKey>\r\n"
           L"\t\t\t\t<keyType>");
    Append(pszXml, PROFILE_XML_SIZE, (KeyLength == 64) ? L"networkKey" : L"passPhrase");
    Append(pszXml, PROFILE_XML_SIZE,
           L"</keyType>\r\n"
           L"\t\t\t\t<protected>false</protected>\r\n"
           L"\t\t\t\t<keyMaterial>");
    AppendEscaped(pszXml, PROFILE_XML_SIZE, pszKey);
    Append(pszXml, PROFILE_XML_SIZE,
           L"</keyMaterial>\r\n"
           L"\t\t\t</sharedKey>\r\n"
           L"\t\t</security>\r\n"
           L"\t</MSM>\r\n"
           L"</WLANProfile>\r\n");

    ExpectNotification(WLAN_NOTIFICATION_SOURCE_ACM, wlan_notification_acm_profile_change);

    dwResult = WlanSetProfile(hClient, &InterfaceGuid, 0, pszXml, NULL, TRUE, NULL, &dwReason);

    SecureZeroMemory(pszXml, PROFILE_XML_SIZE * sizeof(WCHAR));
    HeapFree(GetProcessHeap(), 0, pszXml);

    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanSetProfile failed: %lu, reason 0x%lX\n", dwResult, dwReason);
        return dwResult;
    }

    wprintf(L"Saved profile '%s'%s\n", pszSsid,
            bManual ? L"" : L", the service connects to it when it is in range");

    if (!WaitForNotification(5 * 1000))
        wprintf(L"No profile change notification\n");

    return ERROR_SUCCESS;
}

static
DWORD
DoProfiles(VOID)
{
    PWLAN_PROFILE_INFO_LIST pList = NULL;
    DWORD dwResult, i;

    dwResult = WlanGetProfileList(hClient, &InterfaceGuid, NULL, &pList);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanGetProfileList failed: %lu\n", dwResult);
        return dwResult;
    }

    wprintf(L"%lu profiles, first is preferred\n", pList->dwNumberOfItems);
    for (i = 0; i < pList->dwNumberOfItems; i++)
        wprintf(L"%lu: %s\n", i, pList->ProfileInfo[i].strProfileName);

    WlanFreeMemory(pList);
    return ERROR_SUCCESS;
}

static
DWORD
DoShow(PCWSTR pszName,
       BOOL bPlain)
{
    PWSTR pszXml = NULL;
    DWORD dwFlags = bPlain ? WLAN_PROFILE_GET_PLAINTEXT_KEY : 0;
    DWORD dwAccess = 0;
    DWORD dwResult;

    dwResult = WlanGetProfile(hClient, &InterfaceGuid, pszName, NULL, &pszXml, &dwFlags, &dwAccess);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanGetProfile failed: %lu\n", dwResult);
        return dwResult;
    }

    wprintf(L"Flags 0x%lX, access 0x%lX\n%s\n", dwFlags, dwAccess, pszXml);
    WlanFreeMemory(pszXml);
    return ERROR_SUCCESS;
}

static
DWORD
DoDelete(PCWSTR pszName)
{
    DWORD dwResult;

    dwResult = WlanDeleteProfile(hClient, &InterfaceGuid, pszName, NULL);
    if (dwResult != ERROR_SUCCESS)
        wprintf(L"WlanDeleteProfile failed: %lu\n", dwResult);
    else
        wprintf(L"Deleted profile '%s'\n", pszName);

    return dwResult;
}

static
DWORD
DoConnect(PCWSTR pszName)
{
    WLAN_CONNECTION_PARAMETERS Parameters;
    DWORD dwResult;

    ZeroMemory(&Parameters, sizeof(Parameters));
    Parameters.wlanConnectionMode = wlan_connection_mode_profile;
    Parameters.strProfile = pszName;
    Parameters.dot11BssType = dot11_BSS_type_infrastructure;

    ExpectNotification(WLAN_NOTIFICATION_SOURCE_ACM, wlan_notification_acm_connection_complete);

    dwResult = WlanConnect(hClient, &InterfaceGuid, &Parameters, NULL);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanConnect failed: %lu\n", dwResult);
        return dwResult;
    }

    wprintf(L"Connecting to '%s'...\n", pszName);
    if (!WaitForNotification(60 * 1000))
    {
        wprintf(L"No connection after 60 seconds\n");
        return ERROR_TIMEOUT;
    }

    if (LastReason != WLAN_REASON_CODE_SUCCESS)
    {
        wprintf(L"The connection failed, reason 0x%lX%s\n", LastReason,
                (LastReason == WLAN_REASON_CODE_SECURITY_FAILURE) ? L" (wrong passphrase?)" : L"");
        return ERROR_GEN_FAILURE;
    }

    wprintf(L"Connected\n");
    return ERROR_SUCCESS;
}

static
DWORD
DoDisconnect(VOID)
{
    DWORD dwResult;

    ExpectNotification(WLAN_NOTIFICATION_SOURCE_ACM, wlan_notification_acm_disconnected);

    dwResult = WlanDisconnect(hClient, &InterfaceGuid, NULL);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanDisconnect failed: %lu\n", dwResult);
        return dwResult;
    }

    if (!WaitForNotification(10 * 1000))
        wprintf(L"No disconnected notification, maybe it was not connected\n");

    return ERROR_SUCCESS;
}

int
wmain(int argc, WCHAR *argv[])
{
    DWORD dwInterface = 0;
    DWORD dwVersion, dwResult;
    PCWSTR pszCommand;
    int Arg = 1;

    if (argc > 2 && _wcsicmp(argv[1], L"-i") == 0)
    {
        dwInterface = wcstoul(argv[2], NULL, 10);
        Arg = 3;
    }

    if (Arg >= argc)
    {
        Usage();
        return 1;
    }
    pszCommand = argv[Arg++];

    hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!hEvent)
        return 1;

    dwResult = WlanOpenHandle(WLAN_API_VERSION_2_0, NULL, &dwVersion, &hClient);
    if (dwResult != ERROR_SUCCESS)
    {
        wprintf(L"WlanOpenHandle failed: %lu, is wlansvc running?\n", dwResult);
        return 1;
    }

    dwResult = WlanRegisterNotification(hClient,
                                        WLAN_NOTIFICATION_SOURCE_ACM | WLAN_NOTIFICATION_SOURCE_MSM,
                                        FALSE, NotificationCallback, NULL, NULL, NULL);
    if (dwResult != ERROR_SUCCESS)
        wprintf(L"WlanRegisterNotification failed: %lu, no notifications\n", dwResult);

    dwResult = SelectInterface(dwInterface, _wcsicmp(pszCommand, L"list") == 0);
    if (dwResult != ERROR_SUCCESS || _wcsicmp(pszCommand, L"list") == 0)
        goto Done;

    if (_wcsicmp(pszCommand, L"scan") == 0)
    {
        dwResult = DoScan();
    }
    else if (_wcsicmp(pszCommand, L"add") == 0 && Arg + 1 < argc)
    {
        dwResult = DoAdd(argv[Arg], argv[Arg + 1],
                         Arg + 2 < argc && _wcsicmp(argv[Arg + 2], L"manual") == 0);
    }
    else if (_wcsicmp(pszCommand, L"profiles") == 0)
    {
        dwResult = DoProfiles();
    }
    else if (_wcsicmp(pszCommand, L"show") == 0 && Arg < argc)
    {
        dwResult = DoShow(argv[Arg], Arg + 1 < argc && _wcsicmp(argv[Arg + 1], L"plain") == 0);
    }
    else if (_wcsicmp(pszCommand, L"delete") == 0 && Arg < argc)
    {
        dwResult = DoDelete(argv[Arg]);
    }
    else if (_wcsicmp(pszCommand, L"connect") == 0 && Arg < argc)
    {
        dwResult = DoConnect(argv[Arg]);
    }
    else if (_wcsicmp(pszCommand, L"disconnect") == 0)
    {
        dwResult = DoDisconnect();
    }
    else if (_wcsicmp(pszCommand, L"watch") == 0)
    {
        wprintf(L"Waiting for notifications, Ctrl+C ends\n");
        Sleep(INFINITE);
    }
    else
    {
        Usage();
        dwResult = ERROR_INVALID_PARAMETER;
    }

Done:
    WlanCloseHandle(hClient, NULL);
    CloseHandle(hEvent);
    return (dwResult == ERROR_SUCCESS) ? 0 : 1;
}

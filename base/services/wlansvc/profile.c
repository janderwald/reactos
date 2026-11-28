/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     WLAN profile XML
 */

#include "precomp.h"

#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <wincrypt.h>

#define NDEBUG
#include <debug.h>

typedef struct _XML_EDIT
{
    PCWSTR pStart;
    PCWSTR pEnd;
    PCWSTR pszText;
} XML_EDIT, *PXML_EDIT;

/*
 * Finds <Tag>content</Tag> in the text up to pszEnd (NULL: the whole text).
 * The profile elements have no attributes, only the root has the namespace.
 */
static
PCWSTR
WlanSvcFindElement(PCWSTR pszXml,
                   PCWSTR pszEnd,
                   PCWSTR pszTag,
                   PCWSTR *ppszContentEnd)
{
    WCHAR szTag[40];
    PCWSTR pszOpen, pszClose;
    size_t cchTag = wcslen(pszTag);

    if (cchTag + 4 > ARRAYSIZE(szTag))
        return NULL;

    szTag[0] = L'<';
    wcscpy(szTag + 1, pszTag);
    wcscat(szTag, L">");
    pszOpen = wcsstr(pszXml, szTag);
    if (!pszOpen || (pszEnd && pszOpen >= pszEnd))
        return NULL;
    pszOpen += cchTag + 2;

    szTag[0] = L'<';
    szTag[1] = L'/';
    wcscpy(szTag + 2, pszTag);
    wcscat(szTag, L">");
    pszClose = wcsstr(pszOpen, szTag);
    if (!pszClose || (pszEnd && pszClose > pszEnd))
        return NULL;

    *ppszContentEnd = pszClose;
    return pszOpen;
}

/* Decodes the text of an element without the outer white space */
static
BOOL
WlanSvcDecodeText(PCWSTR pszText,
                  PCWSTR pszTextEnd,
                  PWSTR pszValue,
                  DWORD cchValue)
{
    static const struct
    {
        PCWSTR pszName;
        WCHAR Char;
    } Entities[] =
    {
        { L"amp;", L'&' },
        { L"lt;", L'<' },
        { L"gt;", L'>' },
        { L"quot;", L'"' },
        { L"apos;", L'\'' }
    };
    DWORD dwLength = 0, i;
    WCHAR Char;

    while (pszText < pszTextEnd && iswspace(*pszText))
        pszText++;
    while (pszTextEnd > pszText && iswspace(pszTextEnd[-1]))
        pszTextEnd--;

    while (pszText < pszTextEnd)
    {
        Char = *pszText++;
        if (Char == L'&')
        {
            for (i = 0; i < ARRAYSIZE(Entities); i++)
            {
                if (wcsncmp(pszText, Entities[i].pszName, wcslen(Entities[i].pszName)) == 0)
                {
                    Char = Entities[i].Char;
                    pszText += wcslen(Entities[i].pszName);
                    break;
                }
            }
            if (i == ARRAYSIZE(Entities))
                return FALSE;
        }

        if (dwLength + 1 >= cchValue)
            return FALSE;
        pszValue[dwLength++] = Char;
    }

    pszValue[dwLength] = UNICODE_NULL;
    return TRUE;
}

static
BOOL
WlanSvcGetElementText(PCWSTR pszXml,
                      PCWSTR pszEnd,
                      PCWSTR pszTag,
                      PWSTR pszValue,
                      DWORD cchValue)
{
    PCWSTR pszText, pszTextEnd;

    pszText = WlanSvcFindElement(pszXml, pszEnd, pszTag, &pszTextEnd);
    if (!pszText)
        return FALSE;

    return WlanSvcDecodeText(pszText, pszTextEnd, pszValue, cchValue);
}

/* Escapes a text for the XML, free it with HeapFree */
static
PWSTR
WlanSvcEscapeText(PCWSTR pszText)
{
    PWSTR pszEscaped, pszOut;
    size_t cchEscaped = 1;
    PCWSTR p;

    for (p = pszText; *p; p++)
        cchEscaped += (*p == L'&' || *p == L'<' || *p == L'>' || *p == L'"' || *p == L'\'') ? 6 : 1;

    pszEscaped = HeapAlloc(GetProcessHeap(), 0, cchEscaped * sizeof(WCHAR));
    if (!pszEscaped)
        return NULL;

    for (p = pszText, pszOut = pszEscaped; *p; p++)
    {
        switch (*p)
        {
            case L'&': wcscpy(pszOut, L"&amp;"); pszOut += 5; break;
            case L'<': wcscpy(pszOut, L"&lt;"); pszOut += 4; break;
            case L'>': wcscpy(pszOut, L"&gt;"); pszOut += 4; break;
            case L'"': wcscpy(pszOut, L"&quot;"); pszOut += 6; break;
            case L'\'': wcscpy(pszOut, L"&apos;"); pszOut += 6; break;
            default: *pszOut++ = *p; break;
        }
    }
    *pszOut = UNICODE_NULL;

    return pszEscaped;
}

/* Replaces parts of the XML, the edits are sorted, free it with HeapFree */
static
PWSTR
WlanSvcEditXml(PCWSTR pszXml,
               const XML_EDIT *pEdits,
               DWORD dwEdits)
{
    PWSTR pszNew, pszOut;
    PCWSTR pszIn = pszXml;
    size_t cchNew = wcslen(pszXml) + 1;
    DWORD i;

    for (i = 0; i < dwEdits; i++)
        cchNew += wcslen(pEdits[i].pszText);

    pszNew = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cchNew * sizeof(WCHAR));
    if (!pszNew)
        return NULL;

    pszOut = pszNew;
    for (i = 0; i < dwEdits; i++)
    {
        CopyMemory(pszOut, pszIn, (pEdits[i].pStart - pszIn) * sizeof(WCHAR));
        pszOut += pEdits[i].pStart - pszIn;
        wcscpy(pszOut, pEdits[i].pszText);
        pszOut += wcslen(pEdits[i].pszText);
        pszIn = pEdits[i].pEnd;
    }
    wcscpy(pszOut, pszIn);

    return pszNew;
}

static
int
WlanSvcHexDigit(WCHAR Char)
{
    if (Char >= L'0' && Char <= L'9')
        return Char - L'0';
    if (Char >= L'a' && Char <= L'f')
        return Char - L'a' + 10;
    if (Char >= L'A' && Char <= L'F')
        return Char - L'A' + 10;
    return -1;
}

/*
 * Protected keys are encrypted with CryptProtectData of the service, which
 * runs as SYSTEM, and stored as hex digits as on Windows
 */
static
PWSTR
WlanSvcProtectKey(PCSTR pszKey)
{
    DATA_BLOB In, Out;
    PWSTR pszHex;
    DWORD i;

    In.pbData = (PBYTE)pszKey;
    In.cbData = (DWORD)strlen(pszKey);
    if (!CryptProtectData(&In, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &Out))
    {
        DPRINT1("CryptProtectData failed %lu\n", GetLastError());
        return NULL;
    }

    pszHex = HeapAlloc(GetProcessHeap(), 0, (Out.cbData * 2 + 1) * sizeof(WCHAR));
    if (pszHex)
    {
        for (i = 0; i < Out.cbData; i++)
        {
            pszHex[2 * i] = L"0123456789ABCDEF"[Out.pbData[i] >> 4];
            pszHex[2 * i + 1] = L"0123456789ABCDEF"[Out.pbData[i] & 0xF];
        }
        pszHex[2 * Out.cbData] = UNICODE_NULL;
    }

    LocalFree(Out.pbData);
    return pszHex;
}

static
BOOL
WlanSvcUnprotectKey(PCWSTR pszHex,
                    PSTR pszKey,
                    DWORD cbKey)
{
    DATA_BLOB In, Out;
    size_t Length = wcslen(pszHex), i;
    int High, Low;
    BOOL bResult = FALSE;

    if (Length == 0 || (Length % 2) != 0)
        return FALSE;

    In.cbData = (DWORD)(Length / 2);
    In.pbData = HeapAlloc(GetProcessHeap(), 0, In.cbData);
    if (!In.pbData)
        return FALSE;

    for (i = 0; i < In.cbData; i++)
    {
        High = WlanSvcHexDigit(pszHex[2 * i]);
        Low = WlanSvcHexDigit(pszHex[2 * i + 1]);
        if (High < 0 || Low < 0)
            goto Done;
        In.pbData[i] = (BYTE)((High << 4) | Low);
    }

    /* Keys of other computers cannot be decrypted */
    if (!CryptUnprotectData(&In, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &Out))
        goto Done;

    if (Out.cbData < cbKey && memchr(Out.pbData, 0, Out.cbData) == NULL)
    {
        CopyMemory(pszKey, Out.pbData, Out.cbData);
        pszKey[Out.cbData] = '\0';
        bResult = TRUE;
    }

    SecureZeroMemory(Out.pbData, Out.cbData);
    LocalFree(Out.pbData);

Done:
    HeapFree(GetProcessHeap(), 0, In.pbData);
    return bResult;
}

/* The profile name is the name before SSIDConfig, which has an SSID name */
static
PCWSTR
WlanSvcFindProfileName(PCWSTR pszXml,
                       PCWSTR *ppszNameEnd)
{
    return WlanSvcFindElement(pszXml, wcsstr(pszXml, L"<SSIDConfig>"), L"name", ppszNameEnd);
}

/* Profile names are shown and are registry value names */
BOOL
WlanSvcIsValidProfileName(PCWSTR pszName)
{
    size_t Length = wcslen(pszName), i;

    if (Length == 0 || Length >= WLAN_MAX_NAME_LENGTH)
        return FALSE;

    for (i = 0; i < Length; i++)
    {
        if (pszName[i] < 0x20)
            return FALSE;
    }

    return TRUE;
}

BOOL
WlanSvcGetProfileName(PCWSTR pszXml,
                      PWSTR pszName,
                      DWORD cchName)
{
    PCWSTR pszText, pszTextEnd;

    pszText = WlanSvcFindProfileName(pszXml, &pszTextEnd);
    if (!pszText || !WlanSvcDecodeText(pszText, pszTextEnd, pszName, cchName))
        return FALSE;

    return WlanSvcIsValidProfileName(pszName);
}

/* Returns the XML with another profile name, free it with HeapFree */
PWSTR
WlanSvcSetProfileName(PCWSTR pszXml,
                      PCWSTR pszName)
{
    XML_EDIT Edit;
    PWSTR pszEscaped, pszNew;

    Edit.pStart = WlanSvcFindProfileName(pszXml, &Edit.pEnd);
    if (!Edit.pStart)
        return NULL;

    pszEscaped = WlanSvcEscapeText(pszName);
    if (!pszEscaped)
        return NULL;

    Edit.pszText = pszEscaped;
    pszNew = WlanSvcEditXml(pszXml, &Edit, 1);
    HeapFree(GetProcessHeap(), 0, pszEscaped);
    return pszNew;
}

/* auto unless the profile says manual */
BOOL
WlanSvcIsAutoConnectProfile(PCWSTR pszXml)
{
    WCHAR szValue[16];

    return !WlanSvcGetElementText(pszXml, NULL, L"connectionMode", szValue, ARRAYSIZE(szValue)) ||
           _wcsicmp(szValue, L"manual") != 0;
}

/* Gets the key of the profile, decrypts a protected key */
static
DWORD
WlanSvcGetProfileKey(PCWSTR pszXml,
                     PSTR pszKey,
                     DWORD cbKey)
{
    WCHAR szValue[1024];
    WCHAR szProtected[16];
    DWORD dwResult = ERROR_SUCCESS;

    if (!WlanSvcGetElementText(pszXml, NULL, L"keyMaterial", szValue, ARRAYSIZE(szValue)))
        return ERROR_BAD_PROFILE;

    if (WlanSvcGetElementText(pszXml, NULL, L"protected", szProtected, ARRAYSIZE(szProtected)) &&
        _wcsicmp(szProtected, L"true") == 0)
    {
        if (!WlanSvcUnprotectKey(szValue, pszKey, cbKey))
            dwResult = ERROR_BAD_PROFILE;
    }
    else if (!WideCharToMultiByte(CP_UTF8, 0, szValue, -1, pszKey, cbKey, NULL, NULL))
    {
        dwResult = ERROR_BAD_PROFILE;
    }

    SecureZeroMemory(szValue, sizeof(szValue));
    return dwResult;
}

/*
 * Returns the XML for WlanGetProfile, free it with HeapFree. The key is
 * protected unless the caller may see it in plain text.
 */
PWSTR
WlanSvcProfileXmlForClient(PCWSTR pszXml,
                           BOOL bPlainTextKey)
{
    CHAR szKey[256];
    WCHAR szWideKey[256];
    XML_EDIT Edits[2];
    PCWSTR pszKeyStart, pszKeyEnd, pszProtStart, pszProtEnd;
    PWSTR pszKeyText = NULL, pszNew = NULL;
    DWORD dwEdits = 0;

    pszKeyStart = WlanSvcFindElement(pszXml, NULL, L"keyMaterial", &pszKeyEnd);
    if (!pszKeyStart)
    {
        pszNew = HeapAlloc(GetProcessHeap(), 0, (wcslen(pszXml) + 1) * sizeof(WCHAR));
        if (pszNew)
            wcscpy(pszNew, pszXml);
        return pszNew;
    }

    if (WlanSvcGetProfileKey(pszXml, szKey, sizeof(szKey)) != ERROR_SUCCESS)
        return NULL;

    if (bPlainTextKey)
    {
        if (MultiByteToWideChar(CP_UTF8, 0, szKey, -1, szWideKey, ARRAYSIZE(szWideKey)))
            pszKeyText = WlanSvcEscapeText(szWideKey);
        SecureZeroMemory(szWideKey, sizeof(szWideKey));
    }
    else
    {
        pszKeyText = WlanSvcProtectKey(szKey);
    }
    SecureZeroMemory(szKey, sizeof(szKey));

    if (!pszKeyText)
        return NULL;

    /* protected comes before keyMaterial in sharedKey */
    pszProtStart = WlanSvcFindElement(pszXml, pszKeyStart, L"protected", &pszProtEnd);
    if (pszProtStart)
    {
        Edits[dwEdits].pStart = pszProtStart;
        Edits[dwEdits].pEnd = pszProtEnd;
        Edits[dwEdits].pszText = bPlainTextKey ? L"false" : L"true";
        dwEdits++;
    }
    else if (!bPlainTextKey)
    {
        /* Before <keyMaterial> */
        Edits[dwEdits].pStart = Edits[dwEdits].pEnd = pszKeyStart - wcslen(L"<keyMaterial>");
        Edits[dwEdits].pszText = L"<protected>true</protected>";
        dwEdits++;
    }

    Edits[dwEdits].pStart = pszKeyStart;
    Edits[dwEdits].pEnd = pszKeyEnd;
    Edits[dwEdits].pszText = pszKeyText;
    dwEdits++;

    pszNew = WlanSvcEditXml(pszXml, Edits, dwEdits);

    SecureZeroMemory(pszKeyText, wcslen(pszKeyText) * sizeof(WCHAR));
    HeapFree(GetProcessHeap(), 0, pszKeyText);
    return pszNew;
}

static
DWORD
WlanSvcParseProfileSsid(PCWSTR pszXml,
                        PWLANSUP_CONNECT pConnect)
{
    WCHAR szValue[2 * DOT11_SSID_MAX_LENGTH + 1];
    CHAR szSsid[DOT11_SSID_MAX_LENGTH + 1];
    PCWSTR pszSsid, pszSsidEnd;
    size_t Length, i;
    int High, Low;

    pszSsid = WlanSvcFindElement(pszXml, NULL, L"SSID", &pszSsidEnd);
    if (!pszSsid)
        return ERROR_BAD_PROFILE;

    /* hex has the exact bytes, name may be in any encoding */
    if (WlanSvcGetElementText(pszSsid, pszSsidEnd, L"hex", szValue, ARRAYSIZE(szValue)))
    {
        Length = wcslen(szValue);
        if (Length == 0 || (Length % 2) != 0)
            return ERROR_BAD_PROFILE;

        for (i = 0; i < Length / 2; i++)
        {
            High = WlanSvcHexDigit(szValue[2 * i]);
            Low = WlanSvcHexDigit(szValue[2 * i + 1]);
            if (High < 0 || Low < 0)
                return ERROR_BAD_PROFILE;
            pConnect->Ssid[i] = (UCHAR)((High << 4) | Low);
        }
        pConnect->SsidLength = (ULONG)(Length / 2);
        return ERROR_SUCCESS;
    }

    if (!WlanSvcGetElementText(pszSsid, pszSsidEnd, L"name", szValue, ARRAYSIZE(szValue)) ||
        !WideCharToMultiByte(CP_UTF8, 0, szValue, -1, szSsid, sizeof(szSsid), NULL, NULL))
    {
        return ERROR_BAD_PROFILE;
    }

    Length = strlen(szSsid);
    if (Length == 0)
        return ERROR_BAD_PROFILE;

    CopyMemory(pConnect->Ssid, szSsid, Length);
    pConnect->SsidLength = (ULONG)Length;
    return ERROR_SUCCESS;
}

/*
 * Gets the network and the key of a WLAN profile. Supported are open,
 * WPA-PSK and WPA2-PSK; WEP is not built into the supplicant and 802.1X
 * networks need the wpa_supplicant configuration file.
 */
DWORD
WlanSvcParseProfileXml(PCWSTR pszXml,
                       PWLANSUP_CONNECT pConnect)
{
    WCHAR szAuthentication[32];
    WCHAR szEncryption[32];
    WCHAR szValue[128];
    DWORD dwResult;

    if (!WlanSvcGetProfileName(pszXml, pConnect->ProfileName, ARRAYSIZE(pConnect->ProfileName)))
        pConnect->ProfileName[0] = UNICODE_NULL;

    dwResult = WlanSvcParseProfileSsid(pszXml, pConnect);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    if (WlanSvcGetElementText(pszXml, NULL, L"connectionType", szValue, ARRAYSIZE(szValue)))
        pConnect->bAdhoc = (_wcsicmp(szValue, L"IBSS") == 0);

    if (WlanSvcGetElementText(pszXml, NULL, L"useOneX", szValue, ARRAYSIZE(szValue)) &&
        _wcsicmp(szValue, L"true") == 0)
    {
        return ERROR_NOT_SUPPORTED;
    }

    if (!WlanSvcGetElementText(pszXml, NULL, L"authentication", szAuthentication, ARRAYSIZE(szAuthentication)) ||
        !WlanSvcGetElementText(pszXml, NULL, L"encryption", szEncryption, ARRAYSIZE(szEncryption)))
    {
        return ERROR_BAD_PROFILE;
    }

    if (_wcsicmp(szEncryption, L"AES") == 0)
        pConnect->Cipher = WlanSupCipherCcmp;
    else if (_wcsicmp(szEncryption, L"TKIP") == 0)
        pConnect->Cipher = WlanSupCipherTkip;
    else
        pConnect->Cipher = WlanSupCipherAny;

    if (_wcsicmp(szAuthentication, L"open") == 0 && _wcsicmp(szEncryption, L"none") == 0)
    {
        pConnect->Security = WlanSupSecurityOpen;
        return ERROR_SUCCESS;
    }

    if (_wcsicmp(szAuthentication, L"WPAPSK") == 0 && pConnect->Cipher != WlanSupCipherAny)
        pConnect->Security = WlanSupSecurityWpaPsk;
    else if (_wcsicmp(szAuthentication, L"WPA2PSK") == 0 && pConnect->Cipher != WlanSupCipherAny)
        pConnect->Security = WlanSupSecurityRsnPsk;
    else
        return ERROR_NOT_SUPPORTED;

    return WlanSvcGetProfileKey(pszXml, pConnect->Key, sizeof(pConnect->Key));
}

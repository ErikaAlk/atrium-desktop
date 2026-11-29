#pragma once

#include <windows.h>

inline UINT FinderWillMinimizeMessage()
{
    static const UINT message = RegisterWindowMessageW(L"Atrium.Finder.WillMinimize");
    return message;
}

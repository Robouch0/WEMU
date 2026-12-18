#pragma once

#include <cstdlib>

#ifdef _WIN32
inline int setenv(const char *key, const char *value, int replace)
{
    if (!replace && std::getenv(key))
        return 0;
    return _putenv_s(key, value);
}

inline int unsetenv(const char *key)
{
    return _putenv_s(key, "");
}
#endif

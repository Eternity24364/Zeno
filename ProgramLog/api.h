#pragma once

#if defined(PROGRAMLOG_STATIC)
#define PROGRAMLOG_API
#elif defined(PROGRAMLOG_EXPORTS)
#define PROGRAMLOG_API __declspec(dllexport)
#else
#define PROGRAMLOG_API __declspec(dllimport)
#endif

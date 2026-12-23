/* cl.exe compiles C in its default dialect, without C11's _Static_assert,
 * which rade_c uses. Forced into every C file by wfweb.pro (win32-msvc):
 * the classic negative-size array keeps the check. */
#ifndef WFWEB_C11_STATIC_ASSERT_H
#define WFWEB_C11_STATIC_ASSERT_H
#if !defined(__cplusplus) && !defined(_Static_assert)
#define WFWEB_SA_CAT2(a, b) a##b
#define WFWEB_SA_CAT(a, b) WFWEB_SA_CAT2(a, b)
#define _Static_assert(c, m) typedef char WFWEB_SA_CAT(wfweb_static_assert_, __COUNTER__)[(c) ? 1 : -1]
#endif
#endif

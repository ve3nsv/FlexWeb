#ifndef MSVCGUARD_H
#define MSVCGUARD_H
// Included ahead of every C++ file on Linux (wfweb.pro). QVector's own == / !=
// does not compile with the Visual C++ of the Windows build (its stdext
// iterators are gone), so it does not compile here either: use std::equal,
// or a QList of a type held by pointer.
#ifdef __cplusplus
#define QT_MAKE_CHECKED_ARRAY_ITERATOR(x, N) QVector_compare_does_not_build_on_Windows__see_msvcguard_h(x, N)
#endif
#endif

/*****************************************************************************
Copyright (c) 2026 MariaDB plc.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation; version 2 of the License.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/

#pragma once

#include <stdint.h>

#ifndef _WIN32
#include <sys/types.h>
#endif // _WIN32


#ifdef __cplusplus
extern "C" {
#endif

typedef IF_WIN(const char*,int) Backup_target;

#ifndef _WIN32
/** Copy a file in its entirety.
@param src  source file descriptor
@param dst  target to append src to
@return error code (negative)
@retval 0   on success */
int my_copy_file_fd(int src, int dst);

/** Copy a file given a known length to be copied.
@param src  source file descriptor
@param dst  target to append src to
@param size amount of data to be copied
@return error code (negative)
@retval 0   on success */
int my_copy_file_length_fd(int src, int dst, off_t size);

#endif // _WIN32

#ifdef __cplusplus
}
namespace backup
{

using Target= Backup_target;

inline void* to_void_ptr(const Target &tgt) noexcept
{
  return IF_WIN(const_cast<char*>, reinterpret_cast<void*>)(tgt);
}

inline Target to_target(void* ptr) noexcept
{
  return IF_WIN(static_cast<const char*>(ptr), 
                int(reinterpret_cast<uintptr_t>(ptr)));
}

# ifndef _WIN32

/* Same as my_copy_file_fd but for C++ code. */
int copy_file(int src, int dst) noexcept;

/* Same as for my_copy_file_length_fd but for C++ code. */
int copy_file(int src, int dst, off_t size) noexcept;

# endif // _WIN32
}

#endif // __cplusplus

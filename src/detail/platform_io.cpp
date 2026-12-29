#include "detail/platform_io.hpp"

#include <cerrno>
#include <cstring>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace power_capacity::detail {
namespace {

Status error_from_errno(const std::filesystem::path& path, const char* what, int error) {
  StatusCode code = StatusCode::IoFailure;
  if (error == EACCES || error == EPERM) {
    code = StatusCode::PermissionDenied;
  } else if (error == ENOENT) {
    code = StatusCode::NotFound;
  }
  return Status::error(code, std::string(what) + " '" + path_utf8(path) + "' failed: " +
                                 std::generic_category().message(error));
}

}  // namespace

std::uint64_t current_process_id() noexcept {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(_getpid());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

std::string path_utf8(const std::filesystem::path& path) {
  const std::u8string utf8 = path.u8string();
  return std::string(utf8.begin(), utf8.end());
}

Result<std::uint64_t> file_size(const std::filesystem::path& path) {
  std::error_code error;
  const std::uintmax_t size = std::filesystem::file_size(path, error);
  if (error) {
    if (error == std::errc::no_such_file_or_directory) {
      return Status::error(StatusCode::NotFound, "file not found: '" + path_utf8(path) + "'");
    }
    return Status::error(StatusCode::IoFailure,
                         "could not read the size of '" + path_utf8(path) + "': " + error.message());
  }
  return static_cast<std::uint64_t>(size);
}

Result<std::vector<std::byte>> read_file_bounded(const std::filesystem::path& path,
                                                 std::uint64_t max_bytes) {
  // The size is asked from the open file: a writer may give the name to another file at any
  // moment, and the bytes of one generation must not be cut to the size of another.
  const auto too_large = [&path, max_bytes](std::uint64_t size) {
    return Status::error(StatusCode::LimitExceeded,
                         "artifact '" + path_utf8(path) + "' is " + std::to_string(size) +
                             " bytes, above the configured limit of " +
                             std::to_string(max_bytes) + " bytes");
  };
  const auto changed = [&path] {
    return Status::error(StatusCode::Corruption,
                         "artifact '" + path_utf8(path) + "' changed its size while being read");
  };
#if defined(_WIN32)
  HANDLE file = INVALID_HANDLE_VALUE;
  // Another program may have the file to itself for a moment, or it is being replaced.
  for (int attempt = 0;; ++attempt) {
    file = CreateFileW(path.c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
      break;
    }
    const DWORD code = GetLastError();
    // While a file is replaced its name is gone for an instant, so a missing one is looked for
    // again before that is believed.
    const bool gone = code == ERROR_FILE_NOT_FOUND;
    const bool transient = (code == ERROR_SHARING_VIOLATION && attempt < 100) ||
                           ((code == ERROR_ACCESS_DENIED || gone) && attempt < 5);
    if (!transient) {
      const bool missing = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
      const bool denied = code == ERROR_SHARING_VIOLATION || code == ERROR_ACCESS_DENIED;
      return error_from_errno(path, "opening", missing ? ENOENT : denied ? EACCES : EIO);
    }
    Sleep(gone ? 1 : 20);
  }
  LARGE_INTEGER extent{};
  if (GetFileSizeEx(file, &extent) == 0) {
    CloseHandle(file);
    return error_from_errno(path, "reading the size of", EIO);
  }
  const std::uint64_t size = static_cast<std::uint64_t>(extent.QuadPart);
  if (size > max_bytes) {
    CloseHandle(file);
    return too_large(size);
  }
  std::vector<std::byte> buffer(static_cast<std::size_t>(size));
  std::size_t total = 0;
  while (total < buffer.size()) {
    const std::size_t wanted = buffer.size() - total;
    DWORD read_bytes = 0;
    if (ReadFile(file, buffer.data() + total,
                 static_cast<DWORD>(wanted < (1u << 20) ? wanted : (1u << 20)), &read_bytes,
                 nullptr) == 0) {
      CloseHandle(file);
      return error_from_errno(path, "reading", EIO);
    }
    if (read_bytes == 0) {
      CloseHandle(file);
      return changed();
    }
    total += read_bytes;
  }
  std::byte beyond{};
  DWORD more = 0;
  const bool grew = ReadFile(file, &beyond, 1, &more, nullptr) != 0 && more != 0;
  CloseHandle(file);
  if (grew) {
    return changed();
  }
#else
  const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return error_from_errno(path, "opening", errno);
  }
  struct stat extent {};
  if (::fstat(descriptor, &extent) != 0) {
    const int stat_error = errno;
    ::close(descriptor);
    return error_from_errno(path, "reading the size of", stat_error);
  }
  const std::uint64_t size = static_cast<std::uint64_t>(extent.st_size);
  if (size > max_bytes) {
    ::close(descriptor);
    return too_large(size);
  }
  std::vector<std::byte> buffer(static_cast<std::size_t>(size));
  std::size_t total = 0;
  while (total < buffer.size()) {
    const ssize_t read_bytes = ::read(descriptor, buffer.data() + total, buffer.size() - total);
    if (read_bytes < 0) {
      const int read_error = errno;
      ::close(descriptor);
      return error_from_errno(path, "reading", read_error);
    }
    if (read_bytes == 0) {
      ::close(descriptor);
      return changed();
    }
    total += static_cast<std::size_t>(read_bytes);
  }
  std::byte beyond{};
  const bool grew = ::read(descriptor, &beyond, 1) > 0;
  ::close(descriptor);
  if (grew) {
    return changed();
  }
#endif
  return buffer;
}

Status write_file_durable(const std::filesystem::path& path, std::span<const std::byte> data,
                          std::uint64_t max_bytes) {
  if (data.size() > max_bytes) {
    return Status::error(StatusCode::LimitExceeded,
                         "refusing to write " + std::to_string(data.size()) +
                             " bytes, above the configured limit of " +
                             std::to_string(max_bytes) + " bytes");
  }
#if defined(_WIN32)
  FILE* file = nullptr;
  const errno_t open_error = _wfopen_s(&file, path.wstring().c_str(), L"wbN");
  if (open_error != 0 || file == nullptr) {
    return error_from_errno(path, "creating", open_error == 0 ? EIO : open_error);
  }
  if (!data.empty() && std::fwrite(data.data(), 1, data.size(), file) != data.size()) {
    const int write_error = errno;
    std::fclose(file);
    remove_file(path);
    return error_from_errno(path, "writing", write_error == 0 ? EIO : write_error);
  }
  if (std::fflush(file) != 0) {
    const int flush_error = errno;
    std::fclose(file);
    remove_file(path);
    return error_from_errno(path, "flushing", flush_error == 0 ? EIO : flush_error);
  }
  if (_commit(_fileno(file)) != 0) {
    const int commit_error = errno;
    std::fclose(file);
    remove_file(path);
    return error_from_errno(path, "committing", commit_error == 0 ? EIO : commit_error);
  }
  if (std::fclose(file) != 0) {
    const int close_error = errno;
    remove_file(path);
    return error_from_errno(path, "closing", close_error == 0 ? EIO : close_error);
  }
#else
  const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
  if (descriptor < 0) {
    return error_from_errno(path, "creating", errno);
  }
  std::size_t total = 0;
  while (total < data.size()) {
    const ssize_t written = ::write(descriptor, data.data() + total, data.size() - total);
    if (written < 0) {
      const int write_error = errno;
      ::close(descriptor);
      remove_file(path);
      return error_from_errno(path, "writing", write_error);
    }
    total += static_cast<std::size_t>(written);
  }
  if (::fsync(descriptor) != 0) {
    const int sync_error = errno;
    ::close(descriptor);
    remove_file(path);
    return error_from_errno(path, "flushing", sync_error);
  }
  if (::close(descriptor) != 0) {
    const int close_error = errno;
    remove_file(path);
    return error_from_errno(path, "closing", close_error);
  }
#endif
  return Status::success();
}

Status sync_directory(const std::filesystem::path& directory) {
#if defined(_WIN32)
  (void)directory;
  return Status::error(StatusCode::Unsupported,
                       "directory flush is not available on this platform without opening a "
                       "directory handle with backup semantics");
#else
  // The parent of a bare file name is empty and means the working directory.
  const int descriptor =
      ::open(directory.empty() ? "." : directory.c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return error_from_errno(directory, "opening directory", errno);
  }
  const int result = ::fsync(descriptor);
  const int sync_error = errno;
  ::close(descriptor);
  if (result != 0) {
    return error_from_errno(directory, "flushing directory", sync_error);
  }
  return Status::success();
#endif
}

Status atomic_replace(const std::filesystem::path& from, const std::filesystem::path& to) {
  // While a reader has the target open (an inspection, a backup, an antivirus or
  // indexing scan) the rename fails on Windows until the reader closes it, so
  // it is retried for a bounded time (about 2 s). A directory or a read-only
  // file in the way is not transient and fails at once.
  std::error_code error;
#if defined(_WIN32)
  for (int attempt = 0;; ++attempt) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
      break;
    }
    const DWORD code = GetLastError();
    const DWORD attributes = GetFileAttributesW(to.c_str());
    const bool blocked =
        attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) != 0;
    const bool transient = (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION ||
                            code == ERROR_LOCK_VIOLATION) &&
                           !blocked;
    if (!transient || attempt >= 100) {
      error = std::error_code(static_cast<int>(code), std::system_category());
      break;
    }
    Sleep(20);
  }
#else
  std::filesystem::rename(from, to, error);
#endif
  if (error) {
    return Status::error(StatusCode::IoFailure,
                         "atomic publish of '" + path_utf8(to) + "' from '" + path_utf8(from) +
                             "' failed: " + error.message());
  }
  return Status::success();
}

Status remove_file(const std::filesystem::path& path) noexcept {
  std::error_code error;
  const bool removed = std::filesystem::remove(path, error);
  if (error) {
    return Status::error(StatusCode::IoFailure,
                         "could not remove '" + path_utf8(path) + "': " + error.message());
  }
  if (!removed) {
    return Status::error(StatusCode::NotFound, "nothing to remove at '" + path_utf8(path) + "'");
  }
  return Status::success();
}

Status validate_store_path(const std::filesystem::path& target) {
  if (target.empty() || !target.has_filename()) {
    return Status::error(StatusCode::InvalidArgument,
                         "store path must name a file, got '" + path_utf8(target) + "'");
  }
  const std::filesystem::path parent = target.parent_path();
  if (!parent.empty()) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::status(parent, error);
    if (error) {
      return Status::error(StatusCode::NotFound,
                           "store directory '" + path_utf8(parent) + "' is not accessible: " +
                               error.message());
    }
    if (!std::filesystem::is_directory(status)) {
      return Status::error(StatusCode::InvalidArgument,
                           "store directory '" + path_utf8(parent) + "' is not a directory");
    }
  }

  std::error_code error;
  const std::filesystem::file_status status = std::filesystem::symlink_status(target, error);
  if (error) {
    if (error == std::errc::no_such_file_or_directory) {
      return Status::success();
    }
    return Status::error(StatusCode::IoFailure,
                         "could not inspect '" + path_utf8(target) + "': " + error.message());
  }
  if (status.type() == std::filesystem::file_type::not_found) {
    return Status::success();
  }
  if (std::filesystem::is_symlink(status)) {
    return Status::error(StatusCode::InvalidArgument,
                         "store path '" + path_utf8(target) +
                             "' is a symbolic link; refusing to publish through it");
  }
  if (std::filesystem::is_directory(status)) {
    return Status::error(StatusCode::InvalidArgument,
                         "store path '" + path_utf8(target) + "' is a directory");
  }
  if (!std::filesystem::is_regular_file(status)) {
    return Status::error(StatusCode::InvalidArgument,
                         "store path '" + path_utf8(target) + "' is not a regular file");
  }
  return Status::success();
}

}  // namespace power_capacity::detail

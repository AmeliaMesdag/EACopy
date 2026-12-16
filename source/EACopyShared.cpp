// (c) Electronic Arts. All Rights Reserved.

#include "EACopyShared.h"
#include <utility>
#include <codecvt>
#include <assert.h>
#if defined(_WIN32)
#define NOMINMAX
#include <shlwapi.h>
#include <strsafe.h>
#include <windows.h>
#include <wincrypt.h>
#include "RestartManager.h"
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "Rstrtmgr.lib")
#else
#include <algorithm>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#endif

//#define EACOPY_USE_OUTPUTDEBUGSTRING
#define EACOPY_IS_DEBUGGER_PRESENT false//::IsDebuggerPresent()

// Use this to use symlinks as workaround to handle long paths... all cases have probably not been tested yet
//#define EACOPY_USE_SYMLINK_FOR_LONGPATHS

#if defined(_WIN32)
#else
#if defined(__APPLE__)
#define EACOPY_STAT_MTIME(st) (st).st_mtimespec
#else
#define EACOPY_STAT_MTIME(st) (st).st_mtim
#endif

namespace eacopy {

void Sleep(uint milliseconds)
{
	struct timespec ts;
	ts.tv_sec = milliseconds / 1000;
	ts.tv_nsec = (milliseconds % 1000) * 1000000;
	int res;
	do { res = nanosleep(&ts, &ts); } while (res && errno == EINTR);
}

thread_local uint t_lastError;
uint GetLastError() { return t_lastError; }
void SetLastError(uint error) { t_lastError = error; }

void setLastErrorFromErrno(int err)
{
	uint error;
	switch (err)
	{
	case 0:				error = 0; break;
	case ENOENT:		error = ERROR_FILE_NOT_FOUND; break;
	case ENOTDIR:		error = ERROR_PATH_NOT_FOUND; break;
	case EACCES:
	case EPERM:			error = ERROR_ACCESS_DENIED; break;
	case EEXIST:		error = ERROR_ALREADY_EXISTS; break;
	case ENOTEMPTY:		error = ERROR_DIR_NOT_EMPTY; break;
	case EBUSY:
	case ETXTBSY:		error = ERROR_SHARING_VIOLATION; break;
	case ENOSPC:		error = ERROR_DISK_FULL; break;
	case EXDEV:			error = ERROR_NOT_SAME_DEVICE; break;
	case ENAMETOOLONG:	error = ERROR_FILENAME_EXCED_RANGE; break;
	case EINVAL:		error = ERROR_INVALID_PARAMETER; break;
	case EBADF:			error = ERROR_INVALID_HANDLE; break;
	default:			error = ErrorFromErrnoFlag | uint(err); break;
	}
	t_lastError = error;
}

int errorToErrno(uint error)
{
	if (error & ErrorFromErrnoFlag)
		return int(error & ~uint(ErrorFromErrnoFlag));
	switch (error)
	{
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:			return ENOENT;
	case ERROR_ACCESS_DENIED:			return EACCES;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS:			return EEXIST;
	case ERROR_DIR_NOT_EMPTY:			return ENOTEMPTY;
	case ERROR_SHARING_VIOLATION:		return EBUSY;
	case ERROR_DISK_FULL:				return ENOSPC;
	case ERROR_NOT_SAME_DEVICE:			return EXDEV;
	case ERROR_FILENAME_EXCED_RANGE:	return ENAMETOOLONG;
	case ERROR_INVALID_PARAMETER:		return EINVAL;
	case ERROR_INVALID_HANDLE:			return EBADF;
	default:							return 0;
	}
}

// Internally all paths use backslash as separator (just like on Windows). Convert to a native path right before calling the OS
String toNativePath(const wchar_t* path)
{
	String str = toString(path);
	std::replace(str.begin(), str.end(), '\\', '/');
	while (str.size() > 1 && str.back() == '/') // Trailing slash would make lstat follow symlinks
		str.pop_back();
	return str;
}

FileTime toFileTime(const struct timespec& ts)
{
	// FILETIME is 100-nanosecond intervals since January 1, 1601 (UTC)
	u64 t = u64(s64(ts.tv_sec) + 11644473600ll) * 10000000ull + u64(ts.tv_nsec) / 100;
	return { uint(t), uint(t >> 32) };
}

struct timespec toTimespec(FileTime ft)
{
	s64 t = s64((u64(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) - 116444736000000000ll;
	s64 sec = t / 10000000;
	s64 rem = t % 10000000;
	if (rem < 0) { rem += 10000000; --sec; }
	struct timespec ts;
	ts.tv_sec = time_t(sec);
	ts.tv_nsec = long(rem * 100);
	return ts;
}

bool isHiddenName(const char* name)
{
	return name[0] == '.' && !(name[1] == 0 || (name[1] == '.' && name[2] == 0));
}

// Fills in FileInfo and returns Windows style attributes. Returns 0 and sets last error on failure.
// Symlinks are reported with FILE_ATTRIBUTE_REPARSE_POINT (just like on Windows) so callers can avoid recursing in to them.
// Symlinks to files report the size and time of the target since that is what will be copied.
uint getFileInfoNative(FileInfo& outInfo, const char* path, const char* name)
{
	outInfo = FileInfo();
	struct stat st;
	if (lstat(path, &st) != 0)
	{
		setLastErrorFromErrno(errno);
		return 0;
	}

	uint attr = 0;
	if (S_ISLNK(st.st_mode))
	{
		attr |= FILE_ATTRIBUTE_REPARSE_POINT;
		struct stat target;
		if (stat(path, &target) == 0)
		{
			if (S_ISDIR(target.st_mode))
				attr |= FILE_ATTRIBUTE_DIRECTORY;
			else
				st = target;
		}
	}

	if (S_ISDIR(st.st_mode))
		attr |= FILE_ATTRIBUTE_DIRECTORY;
	else if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
	{
		// Fifos, sockets and devices can't be copied (opening a fifo would even block). Treat them as non-existing
		SetLastError(ERROR_FILE_NOT_FOUND);
		return 0;
	}

	if (!(attr & FILE_ATTRIBUTE_DIRECTORY))
	{
		if ((st.st_mode & S_IWUSR) == 0)
			attr |= FILE_ATTRIBUTE_READONLY;
		outInfo.fileSize = u64(st.st_size);
	}

	if (isHiddenName(name))
		attr |= FILE_ATTRIBUTE_HIDDEN;
	#if defined(__APPLE__)
	if (st.st_flags & UF_HIDDEN)
		attr |= FILE_ATTRIBUTE_HIDDEN;
	#endif

	outInfo.lastWriteTime = toFileTime(EACOPY_STAT_MTIME(st));

	if (attr == 0)
		attr = FILE_ATTRIBUTE_NORMAL;
	return attr;
}

const char* getNativeFileName(const String& path)
{
	size_t lastSlash = path.find_last_of('/');
	return path.c_str() + (lastSlash == String::npos ? 0 : lastSlash + 1);
}

int CreateDirectoryW(const wchar_t* path, void* lpSecurityAttributes)
{
	String str = toNativePath(path);
	if (mkdir(str.c_str(), 0777) == 0)
		return 1;
	setLastErrorFromErrno(errno);
	return 0;
}

bool RemoveDirectoryW(const wchar_t* path)
{
	String str = toNativePath(path);
	struct stat st;
	if (lstat(str.c_str(), &st) == 0 && S_ISLNK(st.st_mode))
	{
		// Removing a symlink to a directory must remove the link, not the directory it points to
		if (unlink(str.c_str()) == 0)
			return true;
	}
	else if (rmdir(str.c_str()) == 0)
		return true;
	setLastErrorFromErrno(errno);
	return false;
}

bool setNativeHiddenFlag(const String& path, bool hidden)
{
	#if defined(__APPLE__)
	struct stat st;
	if (lstat(path.c_str(), &st) != 0)
	{
		setLastErrorFromErrno(errno);
		return false;
	}
	uint flags = hidden ? (st.st_flags | UF_HIDDEN) : (st.st_flags & ~UF_HIDDEN);
	if (flags == st.st_flags || lchflags(path.c_str(), flags) == 0)
		return true;
	setLastErrorFromErrno(errno);
	return false;
	#else
	// No hidden flag on Linux, files are hidden by having a name starting with '.'
	return !hidden || isHiddenName(getNativeFileName(path));
	#endif
}

bool setFileWritableNative(const String& path, bool writable)
{
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
	{
		if (errno == ENOENT)
			return true; // File doesn't exist. Same behavior as windows version
		setLastErrorFromErrno(errno);
		return false;
	}
	mode_t mode = st.st_mode & 07777;
	mode_t newMode = writable ? (mode | S_IWUSR) : (mode & ~(S_IWUSR | S_IWGRP | S_IWOTH));
	if (newMode == mode || chmod(path.c_str(), newMode) == 0)
		return true;
	setLastErrorFromErrno(errno);
	return false;
}

// Only readonly and hidden have a meaning outside Windows. Directory attributes are ignored, a readonly directory
// on Windows still allows creating files inside it which is not the case for a directory without write permission.
int SetFileAttributesW(const wchar_t* path, uint attributes)
{
	String str = toNativePath(path);
	struct stat st;
	if (lstat(str.c_str(), &st) != 0)
	{
		setLastErrorFromErrno(errno);
		return 0;
	}
	if (S_ISDIR(st.st_mode))
		return 1;
	if (!setFileWritableNative(str, (attributes & FILE_ATTRIBUTE_READONLY) == 0))
		return 0;
	if ((attributes & FILE_ATTRIBUTE_HIDDEN) && !setNativeHiddenFlag(str, true))
		return 0;
	return 1;
}

int fileDescriptor(FileHandle handle)
{
	return (int)(uintptr_t)handle;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MD5 (RFC 1321). Must produce exactly the same hash as the Windows CryptoAPI version since hashes are shared with the server

struct Md5Context
{
	uint32_t state[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	u64 byteCount = 0;
	u8 buffer[64];
};

inline uint32_t md5Rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

void md5Transform(uint32_t state[4], const u8 block[64])
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const int R[64] = {
		7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
		5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
		4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
		6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };

	uint32_t m[16];
	for (int i = 0; i != 16; ++i)
		m[i] = uint32_t(block[i*4]) | (uint32_t(block[i*4+1]) << 8) | (uint32_t(block[i*4+2]) << 16) | (uint32_t(block[i*4+3]) << 24);

	uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
	for (int i = 0; i != 64; ++i)
	{
		uint32_t f;
		int g;
		if (i < 16)			{ f = (b & c) | (~b & d);	g = i; }
		else if (i < 32)	{ f = (d & b) | (~d & c);	g = (5*i + 1) % 16; }
		else if (i < 48)	{ f = b ^ c ^ d;			g = (3*i + 5) % 16; }
		else				{ f = c ^ (b | ~d);			g = (7*i) % 16; }
		uint32_t temp = d;
		d = c;
		c = b;
		b = b + md5Rotl(a + f + K[i] + m[g], R[i]);
		a = temp;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

void md5Update(Md5Context& ctx, const u8* data, u64 size)
{
	uint used = uint(ctx.byteCount % 64);
	ctx.byteCount += size;
	if (used)
	{
		uint toCopy = uint(min(u64(64 - used), size));
		memcpy(ctx.buffer + used, data, toCopy);
		data += toCopy;
		size -= toCopy;
		if (used + toCopy < 64)
			return;
		md5Transform(ctx.state, ctx.buffer);
	}
	for (; size >= 64; data += 64, size -= 64)
		md5Transform(ctx.state, data);
	memcpy(ctx.buffer, data, size_t(size));
}

void md5Final(Md5Context& ctx, u8 digest[16])
{
	u64 bitCount = ctx.byteCount * 8;
	u8 padding[72] = { 0x80 };
	uint used = uint(ctx.byteCount % 64);
	uint padLen = used < 56 ? 56 - used : 120 - used;
	for (int i = 0; i != 8; ++i)
		padding[padLen + i] = u8(bitCount >> (i*8));
	md5Update(ctx, padding, padLen + 8);
	for (int i = 0; i != 4; ++i)
		for (int j = 0; j != 4; ++j)
			digest[i*4 + j] = u8(ctx.state[i] >> (j*8));
}

struct FindFileDataPosix
{
	uint attributes;
	FileInfo info;
	wchar_t name[1024];
};

struct FindFileHandlePosix
{
	DIR* dir = nullptr;	// null when search string had no wildcards and matched a single file
	String dirPath;		// Native path ending with '/'
	WString pattern;
};

} // namespace eacopy
#endif

namespace eacopy
{

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Constants. Tweaked to give best performance in tested scenarios
enum { UseOwnCopyFunction = true };
enum { UseOverlappedCopy = false };
enum { CopyFileWriteThrough = false }; // Enabling this makes all tests slower in our test environment

enum { NoBufferingIOUseTreshold = false }; // Enabling this makes all tests slower in our test environment
enum { NoBufferingIOTreshold = 16 * 1024 * 1024 }; // Treshold for when unbuffered io is enabled if UseBufferedIO_Auto is used

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

thread_local LogContext* t_logContext;

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

CriticalSection::CriticalSection()
{
	#if defined(_WIN32)
	static_assert(sizeof(CRITICAL_SECTION) == sizeof(data), "Need to change size of data to match CRITICAL_SECTION");
	InitializeCriticalSectionAndSpinCount((CRITICAL_SECTION*)&data, 0x00000400);
	#else
	static_assert(sizeof(pthread_mutex_t) <= sizeof(data), "Need to change size of data to match pthread_mutex_t");
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE); // Same semantics as CRITICAL_SECTION
	pthread_mutex_init((pthread_mutex_t*)&data, &attr);
	pthread_mutexattr_destroy(&attr);
	#endif
}

CriticalSection::~CriticalSection()
{
	#if defined(_WIN32)
	DeleteCriticalSection((CRITICAL_SECTION*)&data);
	#else
	pthread_mutex_destroy((pthread_mutex_t*)&data);
	#endif
}

void
CriticalSection::enter()
{
	#if defined(_WIN32)
	EnterCriticalSection((CRITICAL_SECTION*)&data);
	#else
	pthread_mutex_lock((pthread_mutex_t*)&data);
	#endif
}

void
CriticalSection::leave()
{
	#if defined(_WIN32)
	LeaveCriticalSection((CRITICAL_SECTION*)&data);
	#else
	pthread_mutex_unlock((pthread_mutex_t*)&data);
	#endif
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#if !defined(_WIN32)
struct EventPosix
{
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool isSet = false;
};
#endif

Event::Event()
{
	#if defined(_WIN32)
	ev = CreateEvent(nullptr, true, false, nullptr);
	#else
	auto e = new EventPosix();
	pthread_mutex_init(&e->mutex, nullptr);
	pthread_cond_init(&e->cond, nullptr);
	ev = e;
	#endif
}

Event::~Event()
{
	#if defined(_WIN32)
	CloseHandle(ev);
	#else
	auto e = (EventPosix*)ev;
	pthread_cond_destroy(&e->cond);
	pthread_mutex_destroy(&e->mutex);
	delete e;
	#endif
}

void
Event::set()
{
	#if defined(_WIN32)
	SetEvent(ev);
	#else
	auto e = (EventPosix*)ev;
	pthread_mutex_lock(&e->mutex);
	e->isSet = true;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);
	#endif
}

void
Event::reset()
{
	#if defined(_WIN32)
	ResetEvent(ev);
	#else
	auto e = (EventPosix*)ev;
	pthread_mutex_lock(&e->mutex);
	e->isSet = false;
	pthread_mutex_unlock(&e->mutex);
	#endif
}

bool
Event::isSet(uint timeOutMs)
{
	#if defined(_WIN32)
	return WaitForSingleObject(ev, timeOutMs) == WAIT_OBJECT_0;
	#else
	// Manual-reset event, same as the windows version
	auto e = (EventPosix*)ev;
	pthread_mutex_lock(&e->mutex);
	if (!e->isSet && timeOutMs != 0)
	{
		if (timeOutMs == 0xFFFFFFFF)
		{
			while (!e->isSet)
				pthread_cond_wait(&e->cond, &e->mutex);
		}
		else
		{
			struct timespec deadline;
			clock_gettime(CLOCK_REALTIME, &deadline);
			deadline.tv_sec += timeOutMs / 1000;
			deadline.tv_nsec += long(timeOutMs % 1000) * 1000000;
			if (deadline.tv_nsec >= 1000000000)
			{
				deadline.tv_nsec -= 1000000000;
				++deadline.tv_sec;
			}
			while (!e->isSet)
				if (pthread_cond_timedwait(&e->cond, &e->mutex, &deadline) == ETIMEDOUT)
					break;
		}
	}
	bool res = e->isSet;
	pthread_mutex_unlock(&e->mutex);
	return res;
	#endif
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

Thread::Thread()
:	handle(nullptr)
,	exitCode(0)
,	joined(false)
{
}

Thread::Thread(Function<int()>&& f)
:	exitCode(0)
,	joined(false)
{
	start(std::move(f));
}

Thread::~Thread()
{
	if (!handle)
		return;
	wait();
	#if defined(_WIN32)
	CloseHandle(handle);
	#else
	#endif
}

void
Thread::start(Function<int()>&& f)
{
	func = std::move(f);
	#if defined(_WIN32)
	handle = CreateThread(NULL, 0, [](LPVOID p) -> uint { return ((Thread*)p)->func(); }, this, 0, NULL);
	#else
	static_assert(sizeof(pthread_t) <= sizeof(handle), "");
	pthread_t tid;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 8 * 1024 * 1024); // Default on macOS is only 512kb and the code has quite large stack buffers
	int err = pthread_create(&tid, &attr, [](void* p) -> void* { int res = ((Thread*)p)->func(); return (void*)(uintptr_t)(uint)res; }, this);
	pthread_attr_destroy(&attr);
	if (err != 0)
	{
		handle = nullptr;
		logErrorf(L"Failed to create thread: %ls", toWString(strerror(err)).c_str());
		return;
	}
	*(pthread_t*)&handle = tid;
	#endif
}

void
Thread::wait()
{
	if (!handle)
		return;
	if (joined)
		return;
	joined = true;
	#if defined(_WIN32)
	WaitForSingleObject(handle, INFINITE);
	#else
	int* ptr = 0;
	pthread_join(*(pthread_t*)&handle, (void**)&ptr);
	exitCode = (uint)(uintptr_t)ptr;
	#endif
}

bool
Thread::getExitCode(uint& outExitCode)
{
	if (!handle)
		return false;
	#if defined(_WIN32)
	if (GetExitCodeThread(handle, (uint*)&outExitCode))
		return true;
	#else
	if (joined)
	{
		outExitCode = exitCode;
		return true;
	}
	#endif

	logErrorf(L"Failed to get exit code from thread");
	return false;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

LogContext::LogContext(Log& l)
:	log(l)
{
	m_lastContext = t_logContext;
	t_logContext = this;
}

LogContext::~LogContext()
{
	t_logContext = m_lastContext;
}

CriticalSection g_logCs;

void writeToStdout(const wchar_t* str)
{
	#if defined(_WIN32)
	fputws(str, stdout);
	#else
	fputs(toString(str).c_str(), stdout); // Write UTF-8 ourselves so output doesn't depend on the C locale
	#endif
}

#if defined(_WIN32)
constexpr char LogFileLineEnd[] = "\r\n";
#else
constexpr char LogFileLineEnd[] = "\n";
#endif

void Log::writeEntry(bool isDebuggerPresent, const LogEntry& entry)
{
	#if defined(EACOPY_USE_OUTPUTDEBUGSTRING)
	if (isDebuggerPresent)
		OutputDebugStringW(entry.c_str());
	#endif

	if (m_logFile != InvalidFileHandle)
	{
		auto temp = toString(entry.str.c_str());
		IOStats ioStats;
		writeFile(m_logFileName.c_str(), m_logFile, temp.c_str(), temp.size(), ioStats);
		if (entry.linefeed)
			writeFile(m_logFileName.c_str(), m_logFile, LogFileLineEnd, sizeof(LogFileLineEnd) - 1, ioStats);
	}
	else
	{
		ScopedCriticalSection cs(g_logCs);
		writeToStdout(entry.str.c_str());
		if (entry.linefeed)
			writeToStdout(L"\n");
	}

	if (entry.isError && m_cacheRecentErrors)
	{
		ScopedCriticalSection cs(g_logCs);
		if (m_recentErrors.size() > 10)
			m_recentErrors.pop_back();
		m_recentErrors.push_front(entry.str.c_str());
	}
}

uint Log::processLogQueue(bool isDebuggerPresent)
{
	List<LogEntry> temp;
	m_logQueueCs.enter();
	bool flush = m_logQueueFlush;
	temp.swap(*m_logQueue);
	m_logQueueFlush = false;
	m_logQueueCs.leave();
	if (temp.empty())
		return 0;

	for (auto& entry : temp)
		writeEntry(isDebuggerPresent, entry);

	if (!flush)
		return (uint)temp.size();

	if (m_logFile != InvalidFileHandle)
	{
		#if defined(_WIN32)
		FlushFileBuffers(m_logFile);
		#else
		fsync(fileDescriptor(m_logFile));
		#endif
	}
	else
		fflush(stdout);

	return (uint)temp.size();
}

uint Log::logQueueThread()
{
	bool isDebuggerPresent = EACOPY_IS_DEBUGGER_PRESENT;

	IOStats ioStats;
	if (!m_logFileName.empty())
		openFileWrite(m_logFileName.c_str(), m_logFile, ioStats, true, (_OVERLAPPED*)nullptr, false, true, true);

	while (m_logThreadActive)
		if (!processLogQueue(isDebuggerPresent))
			Sleep(5);

	return 0;
}

void Log::init(const wchar_t* logFile, bool logDebug, bool cacheRecentErrors)
{
	m_logDebug = logDebug;
	m_cacheRecentErrors = cacheRecentErrors;
	m_logFileName = logFile ? logFile : L"";
	ScopedCriticalSection cs(m_logQueueCs);
	m_logQueue = new List<LogEntry>();
	m_logThreadActive = true;
	m_logThread = new Thread([this]() { return logQueueThread(); });
}

void Log::deinit(const Function<void()>& lastChanceLogging)
{
	bool isDebuggerPresent = EACOPY_IS_DEBUGGER_PRESENT;

	m_logQueueCs.scoped([&]() { m_logThreadActive = false; });
	
	delete m_logThread;

	ScopedCriticalSection cs(m_logQueueCs);
	processLogQueue(isDebuggerPresent);
	if (lastChanceLogging)
	{
		lastChanceLogging();
		processLogQueue(isDebuggerPresent);
	}
	delete m_logQueue;
	m_logQueue = nullptr;
	IOStats ioStats;
	if (m_logFile != InvalidFileHandle)
		closeFile(m_logFileName.c_str(), m_logFile, AccessType_Write, ioStats);
}

void Log::traverseRecentErrors(const Function<bool(const WString&)>& errorFunc)
{
	ScopedCriticalSection cs(g_logCs);
	for (auto& err : m_recentErrors)
		errorFunc(err);
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void logInternal(const wchar_t* buffer, bool flush, bool linefeed, bool isError)
{
	if (LogContext* context = t_logContext)
	{
		if (context->m_muted)
			return;
		Log& log = context->log;
		ScopedCriticalSection cs(log.m_logQueueCs);
		if (log.m_logQueue)
		{
			if (buffer != nullptr)
				log.m_logQueue->push_back({buffer, linefeed, isError});
			log.m_logQueueFlush |= flush;
		}
	}
	else
	{
		ScopedCriticalSection cs(g_logCs);
		if (buffer != nullptr)
			writeToStdout(buffer);
		if (linefeed)
			writeToStdout(L"\n");

		if (flush)
			fflush(stdout);
		#if defined(EACOPY_USE_OUTPUTDEBUGSTRING)
		if (EACOPY_IS_DEBUGGER_PRESENT)
			if (buffer != nullptr)
				OutputDebugStringW(buffer);
		#endif
	}
}

void logErrorf(const wchar_t* fmt, ...)
{
    va_list arg; 
    va_start(arg, fmt);
	wchar_t buffer[LogBufferSize];
	stringCopy(buffer, eacopy_sizeof_array(buffer), L"!!ERROR - ");
	auto len = wcslen(buffer);
	int written = vswprintf_s(buffer + len, eacopy_sizeof_array(buffer) - len, fmt, arg);
	logInternal(buffer, true, true, true);
	va_end(arg);
	if (LogContext* c = t_logContext)
		c->m_lastError = -1;
}

void logInfo(const wchar_t* str)
{
	logInternal(str, false, false, false);
}

void logFlush()
{
	logInternal(nullptr, true, false, false);
}

void logInfof(const wchar_t* fmt, ...)
{
    va_list arg; 
    va_start(arg, fmt);
	wchar_t buffer[LogBufferSize];
	vswprintf_s(buffer, eacopy_sizeof_array(buffer), fmt, arg);
	logInternal(buffer, false, false, false);
	va_end(arg);
}

void logInfoLinef(const wchar_t* fmt, ...)
{
    va_list arg; 
    va_start(arg, fmt);
	wchar_t buffer[LogBufferSize];
	int count = vswprintf_s(buffer, eacopy_sizeof_array(buffer), fmt, arg);
	if (count)
		logInternal(buffer, false, true, false);
	va_end(arg);
}

void logInfoLinef()
{
	logInternal(L"", false, true, false);
}

void logDebugf(const wchar_t* fmt, ...)
{
	if (LogContext* c = t_logContext)
		if (!c->log.isDebug())
			return;

    va_list arg; 
    va_start(arg, fmt);
	wchar_t buffer[LogBufferSize];
	vswprintf_s(buffer, eacopy_sizeof_array(buffer), fmt, arg);
	logInternal(buffer, false, false, false);
	va_end(arg);
}

void logDebugLinef(const wchar_t* fmt, ...)
{
	if (LogContext* c = t_logContext)
		if (!c->log.isDebug())
			return;

    va_list arg; 
    va_start(arg, fmt);
	wchar_t buffer[LogBufferSize];
	vswprintf_s(buffer, eacopy_sizeof_array(buffer), fmt, arg);
	logInternal(buffer, false, true, false);
	va_end(arg);
}

void logScopeEnter()
{
	if (LogContext* c = t_logContext)
		c->log.m_logQueueCs.enter();
}

void logScopeLeave()
{
	if (LogContext* c = t_logContext)
		c->log.m_logQueueCs.leave();
}

const wchar_t* getPadding(const wchar_t* name)
{
	return L"                     " + wcslen(name);
}

void addCount(wchar_t* buf, uint bufCapacity, uint offset, uint count)
{
	if (count)
	{
		wchar_t countBuf[32];
		itow(count, countBuf, eacopy_sizeof_array(countBuf));
		uint len = wcslen(countBuf);

		swprintf(buf + offset, bufCapacity - offset, L" (%u)%ls", count, L"      " + len);
	}
	else
		wcscat(buf + offset, L"         ");
}

void populateStatsTime(Vector<WString>& stats, const wchar_t* name, u64 ms, uint count)
{
	if (!ms && !count)
		return;
	wchar_t buf[512];
	uint size = swprintf(buf, eacopy_sizeof_array(buf), L"   %ls:%ls%ls", name, getPadding(name), toHourMinSec(ms, 7).c_str());
	addCount(buf, eacopy_sizeof_array(buf), size, count);
	stats.push_back(buf);
}

void populateStatsBytes(Vector<WString>& stats, const wchar_t* name, u64 bytes)
{
	if (!bytes)
		return;
	wchar_t buf[512];
	uint size = swprintf(buf, eacopy_sizeof_array(buf), L"   %ls:%ls%ls", name, getPadding(name), toPretty(bytes, 7).c_str());
	addCount(buf, eacopy_sizeof_array(buf), size, 0);
	stats.push_back(buf);
}
void populateStatsValue(Vector<WString>& stats, const wchar_t* name, float value)
{
	if (!value)
		return;
	wchar_t buf[512];
	uint size = swprintf(buf, eacopy_sizeof_array(buf), L"   %ls:%ls%8.1f", name, getPadding(name), value);
	addCount(buf, eacopy_sizeof_array(buf), size, 0);
	stats.push_back(buf);
}

void populateStatsValue(Vector<WString>& stats, const wchar_t* name, uint value)
{
	if (!value)
		return;
	wchar_t buf[512];
	uint size = swprintf(buf, eacopy_sizeof_array(buf), L"   %ls:%ls%8u", name, getPadding(name), value);
	addCount(buf, eacopy_sizeof_array(buf), size, 0);
	stats.push_back(buf);
}

void populateIOStats(Vector<WString>& stats, const IOStats& ioStats)
{
	populateStatsTime(stats, L"FindFile", ioStats.findFileTime, ioStats.findFileCount);
	populateStatsTime(stats, L"ReadFile", ioStats.readTime, ioStats.createReadCount);
	populateStatsTime(stats, L"WriteFile", ioStats.writeTime, ioStats.createWriteCount);
	populateStatsTime(stats, L"LinkFile", ioStats.createLinkTime, ioStats.createLinkCount);
	populateStatsTime(stats, L"DeleteFile", ioStats.deleteFileTime, ioStats.deleteFileCount);
	populateStatsTime(stats, L"CopyFile", ioStats.copyFileTime, ioStats.copyFileCount);
	populateStatsTime(stats, L"MoveFile", ioStats.moveFileTime, ioStats.moveFileCount);
	populateStatsTime(stats, L"CreateDir", ioStats.createDirTime, ioStats.createDirCount);
	populateStatsTime(stats, L"RemoveDir", ioStats.removeDirTime, ioStats.removeDirCount);
	populateStatsTime(stats, L"FileInfo", ioStats.fileInfoTime, ioStats.fileInfoCount);
	populateStatsTime(stats, L"SetWriteTime", ioStats.setLastWriteTime, ioStats.setLastWriteTimeCount);
}

void logInfoStats(const Vector<WString>& stats)
{
	for (uint i = 0; i < stats.size(); i += 2)
		if (i + 1 < stats.size())
			logInfoLinef(L"%ls%ls", stats[i].c_str(), stats[i + 1].c_str());
		else
			logInfoLinef(L"%ls", stats[i].c_str());
}

void logDebugStats(const Vector<WString>& stats)
{
	for (uint i = 0; i < stats.size(); i += 2)
		if (i + 1 < stats.size())
			logDebugLinef(L"%ls%ls", stats[i].c_str(), stats[i + 1].c_str());
		else
			logDebugLinef(L"%ls", stats[i].c_str());
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#if defined(EACOPY_USE_SYMLINK_FOR_LONGPATHS)

CriticalSection g_temporarySymlinkCacheCs;
Map<WString, WString> g_temporarySymlinkCache;
ScopeGuard g_temporarySymlinkGuard([]()  // Will run at static dtor and remove all symlinks
	{
		for (auto& i : g_temporarySymlinkCache)
			RemoveDirectoryW(i.second.c_str());
	});

bool createTemporarySymlink(const wchar_t* dest, WString& outNewDest)
{
	wchar_t tempPath[MAX_PATH];
	if (!GetTempPathW(MAX_PATH, tempPath))
	{
		logErrorf(L"Failed to get temp path. Reason: %ls", getLastErrorText().c_str());
		return false;
	}

	uint retryCount = 3;
	while (true)
	{
		// Use time as unique id
		uint64_t v;
		if (!QueryPerformanceCounter((union _LARGE_INTEGER*)&v))
		{
			logErrorf(L"Failed to get performance counter value. Reason: %ls", getLastErrorText().c_str());
			return false;
		}

		auto str = std::to_wstring(v);
		wcscat_s(tempPath, eacopy_sizeof_array(tempPath), str.c_str());

		if (!CreateSymbolicLinkW(tempPath, dest, 0))
		{
			if (!retryCount--)
			{
				logErrorf(L"Failed to create symbolic link from %ls to %ls. Reason: %ls", tempPath, dest, getLastErrorText().c_str());
				return false;
			}
			Sleep(1);
			continue;
		}

		outNewDest = tempPath;
		return true;
	}

	return false;
}
#endif

const wchar_t* convertToShortPath(const wchar_t* path, WString& outTempBuffer)
{
#if defined(_WIN32)
	uint pathLen = wcslen(path);
	if (pathLen < MAX_PATH - 12)
		return path;

#if !defined(EACOPY_USE_SYMLINK_FOR_LONGPATHS)

	if (path[0] == L'\\' && path[1] == L'\\')
	{
		if (path[2] == '?') // Already formatted
			return path;
		outTempBuffer = L"\\\\?\\UNC\\";
		outTempBuffer += path + 2;
	}
	else
	{
		outTempBuffer = L"\\\\?\\";
		outTempBuffer += path;

		//outTempBuffer += L"localhost\\";
		//outTempBuffer += path[0];
		//outTempBuffer += L'$';
		//outTempBuffer += path + 2;
	}
	return outTempBuffer.c_str();
#else
	uint position = 220;// Use slightly less length than MAX_PATH to increase chances of reusing symlink for multiple files
	while (path[position] != '\\')
		--position;

	enum { TempBufferCapacity = 1024 };
	wchar_t tempBuffer[TempBufferCapacity];

	wcsncpy_s(tempBuffer, TempBufferCapacity, path, position);

	ScopedCriticalSection cs(g_temporarySymlinkCacheCs);

	auto ins = g_temporarySymlinkCache.insert({tempBuffer, WString()});
	if (ins.second)
	{
		if (!createTemporarySymlink(tempBuffer, ins.first->second))
			return path;
	}

	stringCopy(tempBuffer, TempBufferCapacity, ins.first->second.c_str());
	wcscat_s(tempBuffer, TempBufferCapacity, path + position);

	outTempBuffer = tempBuffer;

	return outTempBuffer.c_str();
#endif
#else
	return path;
#endif
}

bool isDotOrDotDot(const wchar_t* str)
{
	return stringEquals(str, L".") || stringEquals(str, L"..");
}

FindFileHandle
findFirstFile(const wchar_t* searchStr, FindFileData& findFileData, IOStats& ioStats)
{
	++ioStats.findFileCount;
	TimerScope _(ioStats.findFileTime);
#if defined(_WIN32)
	WString tempBuffer;
	searchStr = convertToShortPath(searchStr, tempBuffer);
	static_assert(sizeof(WIN32_FIND_DATAW) <= sizeof(FindFileData), "");
	return FindFirstFileExW(searchStr, FindExInfoBasic, (WIN32_FIND_DATAW*)&findFileData, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
#else
	static_assert(sizeof(FindFileDataPosix) <= sizeof(FindFileData), "");
	auto& fd = *(FindFileDataPosix*)&findFileData;

	// Split search string in to directory and file name/wildcard
	const wchar_t* lastSlash = nullptr;
	for (const wchar_t* it = searchStr; *it; ++it)
		if (*it == L'\\' || *it == L'/')
			lastSlash = it;
	WString dir = lastSlash ? WString(searchStr, lastSlash + 1) : WString();
	const wchar_t* pattern = lastSlash ? lastSlash + 1 : searchStr;
	String nativeDir = dir.empty() ? String(".") : toNativePath(dir.c_str());

	auto setNotFoundError = [&]()
	{
		// Windows reports a missing directory as ERROR_PATH_NOT_FOUND and a missing file in an existing directory as ERROR_FILE_NOT_FOUND
		struct stat st;
		bool dirExists = stat(nativeDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
		SetLastError(dirExists ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
	};

	if (!wcschr(pattern, L'*') && !wcschr(pattern, L'?'))
	{
		// No wildcards, just look up the single file
		String fullPath = toNativePath(searchStr);
		fd.attributes = getFileInfoNative(fd.info, fullPath.c_str(), getNativeFileName(fullPath));
		if (!fd.attributes)
		{
			if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
				setNotFoundError();
			return InvalidFindFileHandle;
		}
		if (!stringCopy(fd.name, eacopy_sizeof_array(fd.name), pattern))
		{
			SetLastError(ERROR_FILENAME_EXCED_RANGE);
			return InvalidFindFileHandle;
		}
		return new FindFileHandlePosix();
	}

	DIR* d = opendir(nativeDir.c_str());
	if (!d)
	{
		if (errno == ENOENT || errno == ENOTDIR)
			SetLastError(ERROR_PATH_NOT_FOUND);
		else
			setLastErrorFromErrno(errno);
		return InvalidFindFileHandle;
	}

	auto handle = new FindFileHandlePosix();
	handle->dir = d;
	handle->dirPath = nativeDir;
	if (handle->dirPath.back() != '/')
		handle->dirPath += '/';
	handle->pattern = pattern;

	IOStats dummyStats; // Time is already tracked by this function
	if (findNextFile(handle, findFileData, dummyStats))
		return handle;

	findClose(handle, dummyStats);
	SetLastError(ERROR_FILE_NOT_FOUND);
	return InvalidFindFileHandle;
#endif
}

bool
findNextFile(FindFileHandle handle, FindFileData& findFileData, IOStats& ioStats)
{
	TimerScope _(ioStats.findFileTime);
#if defined(_WIN32)
	return FindNextFileW(handle, (WIN32_FIND_DATAW*)&findFileData) != 0;
#else
	auto& h = *(FindFileHandlePosix*)handle;
	auto& fd = *(FindFileDataPosix*)&findFileData;
	if (!h.dir)
	{
		SetLastError(ERROR_NO_MORE_FILES);
		return false;
	}

	while (true)
	{
		errno = 0;
		dirent* entry = readdir(h.dir);
		if (!entry)
		{
			if (errno == 0)
				SetLastError(ERROR_NO_MORE_FILES);
			else
				setLastErrorFromErrno(errno);
			return false;
		}

		WString name = toWString(entry->d_name);
		if (!pathMatchSpec(name.c_str(), h.pattern.c_str()))
			continue;
		if (!stringCopy(fd.name, eacopy_sizeof_array(fd.name), name.c_str()))
			continue;

		String fullPath = h.dirPath + entry->d_name;
		fd.attributes = getFileInfoNative(fd.info, fullPath.c_str(), entry->d_name);
		if (!fd.attributes) // File was removed since readdir or is not a file we can copy (fifo, socket etc)
			continue;
		return true;
	}
#endif
}

void
findClose(FindFileHandle handle, IOStats& ioStats)
{
	TimerScope _(ioStats.findFileTime);
#if defined(_WIN32)
	FindClose(handle);
#else
	auto h = (FindFileHandlePosix*)handle;
	if (h->dir)
		closedir(h->dir);
	delete h;
#endif
}

uint
getFileInfo(FileInfo& outInfo, FindFileData& findFileData)
{
#if defined(_WIN32)
	auto& fd = *(WIN32_FIND_DATAW*)&findFileData;
	outInfo.creationTime = { 0, 0 };
	outInfo.lastWriteTime = *(FileTime*)&fd.ftLastWriteTime;
	outInfo.fileSize = ((u64)fd.nFileSizeHigh << 32) + fd.nFileSizeLow;
	return fd.dwFileAttributes;
#else
	auto& fd = *(FindFileDataPosix*)&findFileData;
	outInfo = fd.info;
	return fd.attributes;
#endif
}

bool
getFileHash(Hash& outHash, const wchar_t* fullFileName, CopyContext& copyContext, IOStats& ioStats, HashContext& hashContext, u64& hashTime)
{
	bool useBufferedIO = true;
	FileHandle handle;
	if (!openFileRead(fullFileName, handle, ioStats, useBufferedIO))
		return false;
	ScopeGuard fileGuard([&]() { closeFile(fullFileName, handle, AccessType_Read, ioStats); });

	HashBuilder builder(hashContext);

	while (true)
	{
		uint toRead = CopyContextBufferSize;
		uint toReadAligned = useBufferedIO ? toRead : (((toRead + 4095) / 4096) * 4096);

		u64 read;
		if (!readFile(fullFileName, handle, copyContext.buffers[0], toReadAligned, read, ioStats))
			return false;
		if (read == 0)
			break;
		if (!builder.add(copyContext.buffers[0], read))
			return false;
	}

	return builder.getHash(outHash);
}

wchar_t*
getFileName(FindFileData& findFileData)
{
#if defined(_WIN32)
	auto& fd = *(WIN32_FIND_DATAW*)&findFileData;
	return fd.cFileName;
#else
	auto& fd = *(FindFileDataPosix*)&findFileData;
	return fd.name;
#endif
}

WString getCleanedupPath(wchar_t* path, uint startIndex, bool lastWasSlash)
{
	// Change all slash to backslash
	// Remove double backslashes after <startIndex> character..
	// Add backslash at the end if missing

	uint pathLen = wcslen(path);
	if (pathLen < startIndex)
		startIndex = pathLen;
	wchar_t tempBuffer[4096];
	stringCopy(tempBuffer, eacopy_sizeof_array(tempBuffer), path);
	wchar_t* readIt = tempBuffer + startIndex;
	wchar_t* writeIt = tempBuffer + startIndex;
	while (*readIt)
	{
		wchar_t c = *readIt;
		bool isSlash = c == '/' || c == '\\';
		++readIt;

		if (isSlash && lastWasSlash)
			continue;
		lastWasSlash = isSlash;

		*writeIt = isSlash ? L'\\' : c;
		++writeIt;
	}
	if (!lastWasSlash)
	{
		*writeIt = L'\\';
		++writeIt;
	}
	*writeIt = 0;

	return tempBuffer;
}

bool isLocalPath(const wchar_t* path)
{
	return path[1] != L'\\';
}

void removeTemporarySymlinks(const wchar_t* path)
{
#if defined(EACOPY_USE_SYMLINK_FOR_LONGPATHS)
	uint pathLen = wcslen(path);
	if (pathLen < MAX_PATH - 12)
		return;

	g_temporarySymlinkCacheCs.enter();
	ScopeGuard csGuard([&]() { g_temporarySymlinkCacheCs.leave();; });

	auto it = g_temporarySymlinkCache.upper_bound(path);
	while (it != g_temporarySymlinkCache.end())
	{
		if (StrCmpNIW(it->first.c_str(), path, pathLen) > 0)
			break;
		RemoveDirectoryW(it->second.c_str());
		it = g_temporarySymlinkCache.erase(it);
	}

	g_temporarySymlinkCache.clear();
#endif
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

uint getFileInfo(FileInfo& outInfo, const wchar_t* fullFileName, IOStats& ioStats)
{
	++ioStats.fileInfoCount;
	TimerScope _(ioStats.fileInfoTime);

	#if defined(_WIN32)
	WString temp;
	fullFileName = convertToShortPath(fullFileName, temp);

	WIN32_FILE_ATTRIBUTE_DATA fd;
	BOOL ret = GetFileAttributesExW(fullFileName, GetFileExInfoStandard, &fd);
	if (ret == 0)
	{
		outInfo = FileInfo();
		return 0;
	}

	outInfo.creationTime = { 0, 0 }; //fd.ftCreationTime;
	outInfo.lastWriteTime = *(FileTime*)&fd.ftLastWriteTime;
	outInfo.fileSize = ((u64)fd.nFileSizeHigh << 32) + fd.nFileSizeLow;
	return fd.dwFileAttributes;
	#else
	String str = toNativePath(fullFileName);
	return getFileInfoNative(outInfo, str.c_str(), getNativeFileName(str));
	#endif
}

bool equals(const FileInfo& a, const FileInfo& b)
{
	return memcmp(&a, &b, sizeof(FileInfo)) == 0;
}

bool replaceIfSymLink(const wchar_t* directory, uint attributes, IOStats& ioStats)
{
	bool isDir = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (!isDir)
	{
		logErrorf(L"Trying to treat file as directory %ls: %ls", directory, getLastErrorText().c_str());
		return false;
	}

	bool isSymlink = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
	if (!isSymlink)
		return true;

	{
		// Delete reparsepoint and treat path as not existing
		++ioStats.removeDirCount;
		TimerScope _(ioStats.removeDirTime);
		if (!RemoveDirectoryW(directory))
		{
			logErrorf(L"Trying to remove reparse point while ensuring directory %ls: %ls", directory, getLastErrorText().c_str());
			return false;
		}
	}

	++ioStats.createDirCount;
	TimerScope _(ioStats.createDirTime);
	if (CreateDirectoryW(directory, NULL) != 0)
		return true;

	logErrorf(L"Error creating directory %ls: %ls", directory, getLastErrorText().c_str());
	return false;
}

bool ensureDirectory(const wchar_t* directory, uint attributes, IOStats& ioStats, bool replaceIfSymlink, bool expectCreationAndParentExists, FilesSet* outCreatedDirs)
{
	// This is an optimization to reduce kernel calls
	if (expectCreationAndParentExists)
	{
		{
			++ioStats.createDirCount;
			TimerScope _(ioStats.createDirTime);
			if (CreateDirectoryW(directory, NULL) != 0)
			{
				if (attributes != 0 && attributes & FILE_ATTRIBUTE_DIRECTORY)
					if (!SetFileAttributesW(directory, attributes))
						return false;
				if (outCreatedDirs)
					outCreatedDirs->insert(directory);
				return true;
			}
		}
		if (GetLastError() == ERROR_ALREADY_EXISTS) 
		{
			FileInfo dirInfo;
			uint destDirAttributes = getFileInfo(dirInfo, directory, ioStats);
			if (!destDirAttributes)
			{
				logErrorf(L"Trying to get info for %ls: %ls", directory, getLastErrorText().c_str());
				return false;
			}

			if (!(destDirAttributes & FILE_ATTRIBUTE_DIRECTORY))
			{
				logErrorf(L"Trying to treat file as directory %ls", directory);
				return false;
			}

			if (replaceIfSymlink)
				if (!replaceIfSymLink(directory, destDirAttributes, ioStats))
					return false;
			return true;
		}
	}

	WString temp;
	size_t pathLen = wcslen(directory);
	if (pathLen > 3) // If path is like "d:\" we don't want to remove the last slash
	{
		while (directory[pathLen-1] == '\\')
		{
			temp.assign(directory, directory + pathLen - 1);
			directory = temp.c_str();
		}
	}

	const wchar_t* lastBackslash = wcsrchr(directory, '\\');
	if (!lastBackslash)
	{
		if (directory[1] == L':') // We got all the way to the root
			return true;
		logErrorf(L"Error validating directory %ls: Bad format.. must contain a slash", directory);
		return false;
	}

	FileInfo dirInfo;
	uint destDirAttributes = getFileInfo(dirInfo, directory, ioStats);
	if (destDirAttributes & FILE_ATTRIBUTE_DIRECTORY)
	{
		if (replaceIfSymlink)
			if (!replaceIfSymLink(directory, destDirAttributes, ioStats))
				return false;
		return true;
	}
	else
	{
		if (destDirAttributes != 0)
		{
			logErrorf(L"Trying to treat file as directory %ls", directory);
			return false;
		}
		uint error = GetLastError();
		if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
		{
			logErrorf(L"Error getting attributes from directory %ls: %ls", directory, getErrorText(error).c_str());
			return false;
		}
	}

	#if !defined(_WIN32)
	if (lastBackslash == directory) // Parent is the root directory
		lastBackslash = nullptr;
	#endif

	if (lastBackslash)
	{
		WString shorterDirectory(directory, 0, lastBackslash - directory);
		if (!ensureDirectory(shorterDirectory.c_str(), attributes, ioStats, false, false, outCreatedDirs))
			return false;
	}

	{
		++ioStats.createDirCount;
		TimerScope _(ioStats.createDirTime);
		WString tempBuffer;
		const wchar_t* validDirectory = convertToShortPath(directory, tempBuffer);
		if (CreateDirectoryW(validDirectory, NULL) != 0)
		{
			if (attributes != 0 && attributes & FILE_ATTRIBUTE_DIRECTORY)
				if (!SetFileAttributesW(validDirectory, attributes))
					return false;

			if (outCreatedDirs)
				outCreatedDirs->insert(directory);
			return true;
		}
	}

	uint error = GetLastError();
	if (error == ERROR_ALREADY_EXISTS) 
		return true;

	logErrorf(L"Error creating directory %ls: %ls", directory, getErrorText(error).c_str());
	return false;
}

bool isError(uint error, bool errorOnMissingFile)
{
	return errorOnMissingFile || (ERROR_FILE_NOT_FOUND != error && ERROR_PATH_NOT_FOUND != error);
}

bool deleteAllFiles(const wchar_t* directory, bool& outPathFound, IOStats& ioStats, bool errorOnMissingFile)
{
	outPathFound = true;
	FindFileData fd;
	WString dir(directory);
	if (dir[dir.length()-1] != L'\\')
		dir += L'\\';
	WString searchStr = dir + L"*.*";
	FindFileHandle findHandle = findFirstFile(searchStr.c_str(), fd, ioStats); 
	if(findHandle == InvalidFileHandle)
	{
		uint error = GetLastError();
		if (ERROR_PATH_NOT_FOUND == error)
		{
			outPathFound = false;
			return true;
		}

		logErrorf(L"deleteDirectory failed using FindFirstFile for directory %ls: %ls", directory, getErrorText(error).c_str());
		return false;
	}

	ScopeGuard closeFindGuard([&]() { findClose(findHandle, ioStats); });

	do
	{ 
		FileInfo fileInfo;
		uint fileAttr = getFileInfo(fileInfo, fd);
		const wchar_t* fileName = getFileName(fd);
		if(!(fileAttr & FILE_ATTRIBUTE_DIRECTORY))
		{
			WString fullName(dir + fileName);
			if (fileAttr & FILE_ATTRIBUTE_READONLY)
				if (!setFileWritable(fullName.c_str(), true))
					if (isError(GetLastError(), errorOnMissingFile))
					{
						logErrorf(L"Failed to set file attributes to writable for file %ls", fullName.c_str());
						return false;
					}

			if (!deleteFile(fullName.c_str(), ioStats, errorOnMissingFile))
				return false;
		}
		else if (!isDotOrDotDot(fileName))
		{
			WString fullName(dir + fileName);
			bool isSymlink = (fileAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
			if (isSymlink)
			{
				WString buffer;
				const wchar_t* fullName2 = convertToShortPath(fullName.c_str(), buffer);
				// Delete reparsepoint and treat path as not existing
				++ioStats.removeDirCount;
				TimerScope _(ioStats.removeDirTime);
				if (!RemoveDirectoryW(fullName2))
				{
					uint error = GetLastError();
					if (isError(error, errorOnMissingFile))
					{
						logErrorf(L"Trying to remove reparse point while ensuring directory %ls: %ls", directory, getErrorText(fullName2, error).c_str());
						return false;
					}
				}
			}
			else if (!deleteDirectory(fullName.c_str(), ioStats, errorOnMissingFile))
				return false;
		}

	}
	while(findNextFile(findHandle, fd, ioStats)); 

	uint error = GetLastError();

	closeFindGuard.execute(); // Need to close find handle otherwise RemoveDirectory will fail now and then

	if (error == ERROR_NO_MORE_FILES)
		return true;

	logErrorf(L"FindNextFile failed for path %ls", directory);
	return false;
}

bool deleteAllFiles(const wchar_t* directory, IOStats& ioStats, bool errorOnMissingFile)
{
	bool pathFound;
	return deleteAllFiles(directory, pathFound, ioStats, errorOnMissingFile);
}

bool deleteDirectory(const wchar_t* directory, IOStats& ioStats, bool errorOnMissingFile)
{
	bool outPathFound;
	if (!deleteAllFiles(directory, outPathFound, ioStats, errorOnMissingFile))
		return false;

	if (!outPathFound)
		return true;

	// Clear out temporary symlinks
	removeTemporarySymlinks(directory);

	WString tempBuffer;
	const wchar_t* validDirectory = convertToShortPath(directory, tempBuffer);

	++ioStats.removeDirCount;
	TimerScope _(ioStats.removeDirTime);
	if (RemoveDirectoryW(validDirectory))
		return true;

	uint error = GetLastError();
	if (!isError(error, errorOnMissingFile))
		return true;

	logErrorf(L"Trying to remove directory  %ls: %ls", validDirectory, getErrorText(validDirectory, error).c_str());
	return false;
}

bool isAbsolutePath(const wchar_t* path)
{
	#if defined(_WIN32)
	uint pathLen = wcslen(path);
	if (pathLen < 3)
		return false;
	return path[1] == ':' || (path[0] == '\\' && path[1] == '\\');
	#else
	return path[0] == '\\' || path[0] == '/';
	#endif
}

bool getUseBufferedIO(UseBufferedIO use, u64 fileSize)
{
	switch (use)
	{
	case UseBufferedIO_Enabled:
		return true;
	case UseBufferedIO_Disabled:
		return false;
	default: // UseBufferedIO_Auto:
		return NoBufferingIOUseTreshold ? fileSize < NoBufferingIOTreshold : true;
	}
}

bool openFileRead(const wchar_t* fullPath, FileHandle& outFile, IOStats& ioStats, bool useBufferedIO, _OVERLAPPED* overlapped, bool isSequentialScan, bool sharedRead)
{
	TimerScope _(ioStats.createReadTime);
	++ioStats.createReadCount;
	#if defined(_WIN32)
	uint nobufferingFlag = useBufferedIO ? 0 : FILE_FLAG_NO_BUFFERING;
	uint sequentialScanFlag = isSequentialScan ? FILE_FLAG_SEQUENTIAL_SCAN : 0;
	DWORD shareMode = sharedRead ? FILE_SHARE_READ : 0;
	WString temp;
	fullPath = convertToShortPath(fullPath, temp);
	outFile = CreateFileW(fullPath, GENERIC_READ, shareMode, NULL, OPEN_EXISTING, sequentialScanFlag | nobufferingFlag, overlapped);
	if (outFile != InvalidFileHandle)
		return true;

	logErrorf(L"Failed to open file %ls: %ls", fullPath, getErrorText(fullPath, GetLastError()).c_str());
	return false;
	#else
	// Note, there is no equivalent to denying other processes write access (sharedRead) so it is ignored
	String path = toNativePath(fullPath);
	int fileHandle;
	do { fileHandle = open(path.c_str(), O_RDONLY | O_CLOEXEC); } while (fileHandle == -1 && errno == EINTR);
	if (fileHandle == -1)
	{
		setLastErrorFromErrno(errno);
		outFile = InvalidFileHandle;
		logErrorf(L"Failed to open file %ls: %ls", fullPath, getLastErrorText().c_str());
		return false;
	}
	outFile = (FileHandle)(uintptr_t)fileHandle;
	return true;
	#endif
}

bool openFileWrite(const wchar_t* fullPath, FileHandle& outFile, IOStats& ioStats, bool useBufferedIO, _OVERLAPPED* overlapped, bool hidden, bool createAlways, bool sharedRead)
{
	#if defined(_WIN32)
	uint nobufferingFlag = useBufferedIO ? 0 : FILE_FLAG_NO_BUFFERING;
	uint writeThroughFlag = CopyFileWriteThrough ? FILE_FLAG_WRITE_THROUGH : 0;
	DWORD shareMode = sharedRead ? FILE_SHARE_READ : 0;
	uint flagsAndAttributes = nobufferingFlag | writeThroughFlag | FILE_FLAG_SEQUENTIAL_SCAN;
	if (overlapped)
		flagsAndAttributes |= FILE_FLAG_OVERLAPPED;
	if (hidden)
		flagsAndAttributes |= FILE_ATTRIBUTE_HIDDEN;
	if (flagsAndAttributes == 0)
		flagsAndAttributes = FILE_ATTRIBUTE_NORMAL;

	++ioStats.createWriteCount;
	TimerScope _(ioStats.createWriteTime);
	WString temp;
	fullPath = convertToShortPath(fullPath, temp);
	DWORD creationDisposition = createAlways ? CREATE_ALWAYS : OPEN_EXISTING;

	// Make sure destination file is writeable (if exists) before we execute the CreateFileW for write
	if (!setFileWritable(fullPath, true))
	{
		logInfof(L"This destination file has readonly attribute and unable to clear it: %ls\n", fullPath);
	}

	outFile = CreateFileW(fullPath, GENERIC_WRITE, shareMode, NULL, creationDisposition, flagsAndAttributes, NULL);
	if (outFile != InvalidFileHandle)
		return true;
	logErrorf(L"Trying to create file %ls: %ls", fullPath, getErrorText(fullPath, GetLastError()).c_str());
	return false;
	#else
	++ioStats.createWriteCount;
	TimerScope _(ioStats.createWriteTime);
	String path = toNativePath(fullPath);

	// Make sure destination file is writeable (if exists) before we open it for write
	if (!setFileWritableNative(path, true))
		logInfof(L"This destination file has readonly attribute and unable to clear it: %ls\n", fullPath);

	int flags = O_WRONLY | O_CLOEXEC | (createAlways ? (O_CREAT | O_TRUNC) : 0);
	int fileHandle;
	do { fileHandle = open(path.c_str(), flags, 0666); } while (fileHandle == -1 && errno == EINTR);
	if (fileHandle == -1)
	{
		setLastErrorFromErrno(errno);
		outFile = InvalidFileHandle;
		logErrorf(L"Trying to create file %ls: %ls", fullPath, getLastErrorText().c_str());
		return false;
	}
	outFile = (FileHandle)(uintptr_t)fileHandle;
	if (hidden)
		setNativeHiddenFlag(path, true);
	return true;
	#endif
}

bool writeFile(const wchar_t* fullPath, FileHandle& file, const void* data, u64 dataSize, IOStats& ioStats, _OVERLAPPED* overlapped)
{
	++ioStats.writeCount;
	TimerScope _(ioStats.writeTime);
	#if defined(_WIN32)
	if (overlapped)
	{
		if (dataSize >= u64(INT_MAX-1))
		{
			logErrorf(L"TODO: Data size too big, needs implementation");
			return false;
		}

		uint written;
		if (!WriteFile(file, data, (uint)dataSize, &written, overlapped))
			return false;
		return true;
	}

	u64 left = dataSize;
	while (left)
	{
		uint written;
		uint toWrite = (uint)min(left, u64(INT_MAX-1));
		if (!WriteFile(file, data, toWrite, &written, nullptr))
		{
			logErrorf(L"Trying to write data to %ls: %ls", fullPath, getErrorText(fullPath, GetLastError()).c_str());
			if (!overlapped)
				if (CloseHandle(file))
					file = InvalidFileHandle;
			return false;
		}
		(char*&)data += written;
		left -= written;
	}
	return true;
	#else
	int fileHandle = fileDescriptor(file);
	u64 left = dataSize;
	while (left)
	{
		size_t toWrite = (size_t)min(left, u64(INT_MAX-1));
		ssize_t written = write(fileHandle, data, toWrite);
		if (written == -1)
		{
			if (errno == EINTR)
				continue;
			setLastErrorFromErrno(errno);
			logErrorf(L"Trying to write data to %ls: %ls", fullPath, getLastErrorText().c_str());
			if (!overlapped)
				if (close(fileHandle) == 0)
					file = InvalidFileHandle;
			return false;
		}
		(const char*&)data += written;
		left -= u64(written);
	}
	return true;
	#endif
}

bool readFile(const wchar_t* fullPath, FileHandle& file, void* destData, u64 toRead, u64& read, IOStats& ioStats)
{
	TimerScope _(ioStats.readTime);
	++ioStats.readCount;
	#if defined(_WIN32)
	DWORD dwRead = 0;
	bool success = ReadFile(file, destData, toRead, &dwRead, NULL) != 0;
	read = dwRead;
	if (success)
		return true;

	if (GetLastError() == ERROR_IO_PENDING)
		return true;

	logErrorf(L"Fail reading file %ls: %ls", fullPath, getLastErrorText().c_str());
	return false;
	#else
	// Keep reading until request is fulfilled or end of file is reached (same behavior as ReadFile on a file)
	int fileHandle = fileDescriptor(file);
	read = 0;
	while (read < toRead)
	{
		ssize_t size = ::read(fileHandle, (u8*)destData + read, (size_t)min(toRead - read, u64(INT_MAX-1)));
		if (size == -1)
		{
			if (errno == EINTR)
				continue;
			setLastErrorFromErrno(errno);
			logErrorf(L"Fail reading file %ls: %ls", fullPath, getLastErrorText().c_str());
			return false;
		}
		if (size == 0)
			break;
		read += u64(size);
	}
	return true;
	#endif
}

bool setFileAttributes(const wchar_t* fullPath, FileHandle& file, uint attributes)
{
	if (file == InvalidFileHandle)
		return false;
	SetFileAttributesW(fullPath, attributes);
	return true;
}

bool setFileLastWriteTime(const wchar_t* fullPath, FileHandle& file, FileTime lastWriteTime, IOStats& ioStats)
{
	if (file == InvalidFileHandle)
		return false;

	// This should not be needed!
	//if (!FlushFileBuffers(file))
	//{
	//	logErrorf(L"Failed flushing buffer for file %ls: %ls", fullPath, getLastErrorText().c_str());
	//	return false;
	//}

	++ioStats.setLastWriteTimeCount;
	TimerScope _(ioStats.setLastWriteTime);
	#if defined(_WIN32)
	if (SetFileTime(file, NULL, NULL, (FILETIME*)&lastWriteTime))
		return true;
	logErrorf(L"Failed to set file time on %ls", fullPath);
	if (CloseHandle(file))
		file = InvalidFileHandle;
	return false;
	#else
	struct timespec times[2];
	times[0].tv_sec = 0;
	times[0].tv_nsec = UTIME_OMIT; // Leave access time alone
	times[1] = toTimespec(lastWriteTime);
	if (futimens(fileDescriptor(file), times) == 0)
		return true;
	setLastErrorFromErrno(errno);
	logErrorf(L"Failed to set file time on %ls: %ls", fullPath, getLastErrorText().c_str());
	if (close(fileDescriptor(file)) == 0)
		file = InvalidFileHandle;
	return false;
	#endif
}

bool setFilePosition(const wchar_t* fullPath, FileHandle& file, u64 position, IOStats& ioStats)
{
	#if defined(_WIN32)
	LARGE_INTEGER li;
	li.QuadPart = position;

	DWORD dwPtrLow = SetFilePointer(file, li.LowPart, &li.HighPart, FILE_BEGIN);
	if (dwPtrLow != INVALID_SET_FILE_POINTER)
		return true;
	int lastError = GetLastError();
	if (lastError == NO_ERROR)
		return true;
	logErrorf(L"Fail setting file position on file %ls: %ls", fullPath, getErrorText(lastError).c_str());
	return false;
	#else
	if (lseek(fileDescriptor(file), off_t(position), SEEK_SET) != -1)
		return true;
	setLastErrorFromErrno(errno);
	logErrorf(L"Fail setting file position on file %ls: %ls", fullPath, getLastErrorText().c_str());
	return false;
	#endif
}

bool closeFile(const wchar_t* fullPath, FileHandle& file, AccessType accessType, IOStats& ioStats)
{
	if (file == InvalidFileHandle)
		return true;

	++(accessType == AccessType_Read ? ioStats.closeReadCount : ioStats.closeWriteCount);
	TimerScope _(accessType == AccessType_Read ? ioStats.closeReadTime : ioStats.closeWriteTime);
	#if defined(_WIN32)
	bool success = CloseHandle(file) != 0;
	file = InvalidFileHandle;
	if (!success)
		logErrorf(L"Failed to close file %ls", fullPath);
	return success;
	#else
	int fileHandle = fileDescriptor(file);
	file = InvalidFileHandle;
	if (close(fileHandle) == 0)
		return true;
	setLastErrorFromErrno(errno);
	logErrorf(L"Failed to close file %ls: %ls", fullPath, getLastErrorText().c_str());
	return false;
	#endif
}

bool createFile(const wchar_t* fullPath, const FileInfo& info, const void* data, IOStats& ioStats, bool useBufferedIO, bool hidden)
{
	FileHandle file;
	if (!openFileWrite(fullPath, file, ioStats, useBufferedIO, nullptr, hidden))
		return false;
	if (!writeFile(fullPath, file, data, info.fileSize, ioStats))
		return false;
	if (info.lastWriteTime.dwLowDateTime || info.lastWriteTime.dwHighDateTime)
		if (!setFileLastWriteTime(fullPath, file, info.lastWriteTime, ioStats))
			return false;
	return closeFile(fullPath, file, AccessType_Write, ioStats);
}

bool createFileLink(const wchar_t* fullPath, const FileInfo& info, const wchar_t* sourcePath, bool& outSkip, IOStats& ioStats, bool deleteAndRetry)
{
	outSkip = false;
	#if defined(_WIN32)
	WString tempBuffer1;
	fullPath = convertToShortPath(fullPath, tempBuffer1);

	WString tempBuffer2;
	sourcePath = convertToShortPath(sourcePath, tempBuffer2);
	#endif
	do
	{
		{
			++ioStats.createLinkCount;
			TimerScope _(ioStats.createLinkTime);
			#if defined(_WIN32)
			if (CreateHardLinkW(fullPath, sourcePath, NULL))
				return true;
			#else
			if (link(toNativePath(sourcePath).c_str(), toNativePath(fullPath).c_str()) == 0)
				return true;
			setLastErrorFromErrno(errno);
			#endif
		}

		uint error = GetLastError();
		if (error != ERROR_ALREADY_EXISTS)
		{
			logDebugLinef(L"Failed creating hardlink from %ls to %ls: %ls", fullPath, sourcePath, getErrorText(error).c_str());
			return false;
		}

		FileInfo other;
		uint attributes = getFileInfo(other, fullPath, ioStats);
		if (equals(info, other))
		{
			outSkip = true;
			return true;
		}

		if (!deleteAndRetry)
		{
			logDebugLinef(L"Failed creating hardlink from %ls to %ls: %ls", fullPath, sourcePath, getErrorText(error).c_str());
			return false;
		}

		// Delete file and try again
		if (!deleteFile(fullPath, ioStats))
			return false;

	} while (true); // Should only really get here once

	return false;
}

#if defined(_WIN32)
uint internalCopyProgressRoutine(LARGE_INTEGER TotalFileSize, LARGE_INTEGER TotalBytesTransferred, LARGE_INTEGER StreamSize, LARGE_INTEGER StreamBytesTransferred, uint dwStreamNumber, uint dwCallbackReason, HANDLE hSourceFile, HANDLE hDestinationFile, LPVOID lpData)
{
	if (TotalBytesTransferred.QuadPart == TotalFileSize.QuadPart)
		*(u64*)lpData = TotalBytesTransferred.QuadPart;
	return PROGRESS_CONTINUE;
}
#endif

CopyContext::CopyContext()
{
	u8* data = new u8[CopyContextBufferSize * 3];
	buffers[0] = data + CopyContextBufferSize*0;
	buffers[1] = data + CopyContextBufferSize*1;
	buffers[2] = data + CopyContextBufferSize*2;
}

CopyContext::~CopyContext()
{
	delete[] buffers[0];
}

bool copyFile(const wchar_t* source, const wchar_t* dest, bool useSystemCopy, bool failIfExists, bool& outExisted, u64& outBytesCopied, IOStats& ioStats, UseBufferedIO useBufferedIO)
{
	CopyContext copyContext;
	FileInfo sourceInfo;
	uint sourceAttributes = getFileInfo(sourceInfo, source, ioStats);
	if (!sourceAttributes)
	{
		logErrorf(L"Failed to get file info for source file %ls: %ls", source, getLastErrorText().c_str());
		return false;
	}

	if ((sourceAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
	{
		logErrorf(L"Failed to copy source file %ls: File is a directory", source);
		return false;
	}
	return copyFile(source, sourceInfo, sourceAttributes, dest, useSystemCopy, failIfExists, outExisted, outBytesCopied, copyContext, ioStats, useBufferedIO);
}

bool copyFile(const wchar_t* source, const FileInfo& sourceInfo, uint sourceAttributes, const wchar_t* dest, bool useSystemCopy, bool failIfExists, bool& outExisted, u64& outBytesCopied, CopyContext& copyContext, IOStats& ioStats, UseBufferedIO useBufferedIO)
{
	outExisted = false;
	outBytesCopied = 0;

	#if defined(_WIN32)

	// This kind of sucks but since machines might not have long paths enabled we have to work around it by making a symlink and copy through that
	WString tempBuffer1;
	source = convertToShortPath(source, tempBuffer1);

	WString tempBuffer2;
	dest = convertToShortPath(dest, tempBuffer2);

	// Make sure destination file is writeable (if exists) before we execute the CreateFileW for write
	if (!setFileWritable(dest, true))
	{
		logInfof(L"This destination file has readonly attribute and unable to clear it: %ls\n", dest);
	}

	if (UseOwnCopyFunction && !useSystemCopy)
	{
		enum { ReadChunkSize = 2 * 1024 * 1024 };
		static_assert(ReadChunkSize <= CopyContextBufferSize, "ReadChunkSize must be smaller than CopyContextBufferSize");

		uint overlappedFlag = UseOverlappedCopy ? FILE_FLAG_OVERLAPPED : 0;
		uint nobufferingFlag = getUseBufferedIO(useBufferedIO, sourceInfo.fileSize) ? 0 : FILE_FLAG_NO_BUFFERING;
		uint writeThroughFlag = CopyFileWriteThrough ? FILE_FLAG_WRITE_THROUGH : 0;

		OVERLAPPED osWrite = {0,0,0};
		osWrite.Offset = 0xFFFFFFFF;
		osWrite.OffsetHigh = 0xFFFFFFFF;
		osWrite.hEvent = CreateEvent(NULL, FALSE, TRUE, NULL);

		uint flagsAndAttributes = FILE_FLAG_SEQUENTIAL_SCAN | overlappedFlag | nobufferingFlag | writeThroughFlag;

		++ioStats.createWriteCount;
		u64 startCreateWriteTime = getTime();
		HANDLE destFile = CreateFileW(dest, FILE_WRITE_DATA|FILE_WRITE_ATTRIBUTES, 0, NULL, failIfExists ? CREATE_NEW : CREATE_ALWAYS, flagsAndAttributes, &osWrite);
		ioStats.createWriteTime += getTime() - startCreateWriteTime;

		if (destFile == InvalidFileHandle)
		{
			uint error = GetLastError();
			if (ERROR_FILE_EXISTS == error)
			{
				outExisted = true;
				return false;
			}

			logErrorf(L"Failed to create file %ls: %ls", dest, getErrorText(dest, error).c_str());
			return false;
		}

		bool result = true;
		
		ScopeGuard destGuard([&]() { CloseHandle(osWrite.hEvent); result &= closeFile(dest, destFile, AccessType_Write, ioStats); });
		
		OVERLAPPED osRead  = {0,0,0};
		osRead.Offset = 0;
		osRead.OffsetHigh = 0;
		osRead.hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);

		u64 startCreateReadTime = getTime();
		HANDLE sourceFile = CreateFileW(source, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | overlappedFlag | nobufferingFlag, &osRead);
		ioStats.createReadTime += getTime() - startCreateReadTime;
		++ioStats.createReadCount;

		if (sourceFile == InvalidFileHandle)
		{
			logErrorf(L"Failed to open file %ls for read: %ls", source, getErrorText(source, GetLastError()).c_str());
			return false;
		}

		ScopeGuard sourceGuard([&]() { CloseHandle(osRead.hEvent); result &= closeFile(source, sourceFile, AccessType_Read, ioStats); });

		uint activeBufferIndex = 0;
		uint sizeFilled = 0;
		u8* bufferFilled = nullptr;

		u64 left = sourceInfo.fileSize;
		u64 read = 0;
		while (true)
		{
			if (sizeFilled)
			{
				++ioStats.writeCount;
				TimerScope _(ioStats.writeTime);

				if (UseOverlappedCopy && WaitForSingleObject(osWrite.hEvent, INFINITE) != WAIT_OBJECT_0)
				{
					logErrorf(L"WaitForSingleObject failed on write");
					return false;
				}
				
				uint written = 0;
				uint toWrite = nobufferingFlag ? (((sizeFilled + 4095) / 4096) * 4096) : sizeFilled;
				if (!WriteFile(destFile, bufferFilled, toWrite, &written, &osWrite))
				{
					if (GetLastError() != ERROR_IO_PENDING)
					{
						logErrorf(L"Fail writing file %ls: %ls", dest, getLastErrorText().c_str());
						// in the event the write fails, we need to delete the dest file for the next retry
						destGuard.execute();
						DeleteFileW(dest);
						return false;
					}
				}
			}

			sizeFilled = (uint)osRead.InternalHigh;
			bufferFilled = copyContext.buffers[activeBufferIndex];

			if (osRead.InternalHigh)
			{
				if (UseOverlappedCopy && WaitForSingleObject(osRead.hEvent, INFINITE) != WAIT_OBJECT_0)
				{
					logErrorf(L"WaitForSingleObject failed on read");
					return false;
				}
			}

			if (left)
			{
				++ioStats.readCount;
				TimerScope _(ioStats.readTime);

				uint toRead = (uint)min(left, u64(ReadChunkSize));
				activeBufferIndex = (activeBufferIndex + 1) % 3;

				uint toReadAligned = nobufferingFlag ? (((toRead + 4095) / 4096) * 4096) : toRead;

				osRead.Offset = (LONG)read;
				osRead.OffsetHigh = (LONG)(read >> 32);

				if (!ReadFile(sourceFile, copyContext.buffers[activeBufferIndex], toReadAligned, NULL, &osRead))
				{
					if (GetLastError() != ERROR_IO_PENDING)
					{
						logErrorf(L"Fail reading file %ls: %ls", source, getLastErrorText().c_str());
						return false;
					}
				}

				read += toRead;
				left -= toRead;
			}
			else
			{
				if (!osRead.InternalHigh)
				{
					if (UseOverlappedCopy && WaitForSingleObject(osWrite.hEvent, INFINITE) != WAIT_OBJECT_0)
					{
						logErrorf(L"WaitForSingleObject failed on last write");
						return false;
					}
					break;
				}
				osRead.InternalHigh = 0;
			}
		}

		if (sourceAttributes != 0 && !setFileAttributes(dest, destFile, sourceAttributes)) {
			return false;
		}

		if (!setFileLastWriteTime(dest, destFile, sourceInfo.lastWriteTime, ioStats)) {
			return false;
		}

		if (nobufferingFlag)
		{
			LONG lowSize = (LONG)sourceInfo.fileSize;
			LONG highSize = sourceInfo.fileSize >> 32;
			SetFilePointer(destFile, lowSize, &highSize, FILE_BEGIN);
			SetEndOfFile(destFile);
		}

		outBytesCopied = sourceInfo.fileSize;

		return result;
	}
	else
	{
		++ioStats.copyFileCount;
		TimerScope _(ioStats.copyFileTime);
		//BOOL cancel = false;
		//uint flags = COPY_FILE_NO_BUFFERING;
		//if (failIfExists)
		//	flags |= COPY_FILE_FAIL_IF_EXISTS;
		//if (CopyFileExW(source, dest, NULL, NULL, NULL, flags) != 0)
		//if (CopyFileExW(source, dest, (LPPROGRESS_ROUTINE)internalCopyProgressRoutine, &outBytesCopied, &cancel, flags) != 0)
		if (CopyFileW(source, dest, failIfExists) != 0)
		{
			outBytesCopied = sourceInfo.fileSize;
			return true;
		}

		uint error = GetLastError();
		if (ERROR_FILE_EXISTS == error)
		{
			outExisted = true;
			return false;
		}

		logErrorf(L"Failed to copy file %ls to %ls. Reason: %ls", source, dest, getErrorText(error).c_str());
		return false;
	}

	#else

	// useSystemCopy and useBufferedIO are ignored, a plain read/write loop is used
	String from = toNativePath(source);
	String to = toNativePath(dest);

	// Make sure destination file is writeable (if exists) before we open it for write
	if (!failIfExists && !setFileWritableNative(to, true))
		logInfof(L"This destination file has readonly attribute and unable to clear it: %ls\n", dest);

	++ioStats.createReadCount;
	u64 startCreateReadTime = getTime();
	int sourceHandle;
	do { sourceHandle = open(from.c_str(), O_RDONLY | O_CLOEXEC); } while (sourceHandle == -1 && errno == EINTR);
	ioStats.createReadTime += getTime() - startCreateReadTime;
	if (sourceHandle == -1)
	{
		setLastErrorFromErrno(errno);
		logErrorf(L"Failed to open file %ls for read: %ls", source, getLastErrorText().c_str());
		return false;
	}

	bool result = true;
	ScopeGuard sourceGuard([&]() { FileHandle h = (FileHandle)(uintptr_t)sourceHandle; result &= closeFile(source, h, AccessType_Read, ioStats); });

	struct stat sourceStat;
	if (fstat(sourceHandle, &sourceStat) != 0)
	{
		setLastErrorFromErrno(errno);
		logErrorf(L"Failed to get file info for %ls: %ls", source, getLastErrorText().c_str());
		return false;
	}

	++ioStats.createWriteCount;
	u64 startCreateWriteTime = getTime();
	int destFlags = O_WRONLY | O_CREAT | O_CLOEXEC | (failIfExists ? O_EXCL : O_TRUNC);
	int destHandle;
	do { destHandle = open(to.c_str(), destFlags, 0600); } while (destHandle == -1 && errno == EINTR);
	ioStats.createWriteTime += getTime() - startCreateWriteTime;
	if (destHandle == -1)
	{
		int err = errno;
		setLastErrorFromErrno(err);
		if (err == EEXIST)
		{
			SetLastError(ERROR_FILE_EXISTS);
			outExisted = true;
			return false;
		}
		logErrorf(L"Failed to create file %ls: %ls", dest, getLastErrorText().c_str());
		return false;
	}

	FileHandle destFile = (FileHandle)(uintptr_t)destHandle;
	ScopeGuard destGuard([&]() { result &= closeFile(dest, destFile, AccessType_Write, ioStats); });

	auto failAndDeleteDest = [&]()
	{
		// In the event the copy fails, we need to delete the dest file for the next retry
		destGuard.execute();
		unlink(to.c_str());
		return false;
	};

	u8* buffer = copyContext.buffers[0];
	u64 written = 0;
	while (true)
	{
		ssize_t size;
		{
			++ioStats.readCount;
			TimerScope _(ioStats.readTime);
			size = read(sourceHandle, buffer, CopyContextBufferSize);
		}
		if (size == 0)
			break;
		if (size == -1)
		{
			if (errno == EINTR)
				continue;
			setLastErrorFromErrno(errno);
			logErrorf(L"Fail reading file %ls: %ls", source, getLastErrorText().c_str());
			return failAndDeleteDest();
		}

		++ioStats.writeCount;
		TimerScope _(ioStats.writeTime);
		ssize_t pos = 0;
		while (pos < size)
		{
			ssize_t res = write(destHandle, buffer + pos, size_t(size - pos));
			if (res == -1)
			{
				if (errno == EINTR)
					continue;
				setLastErrorFromErrno(errno);
				logErrorf(L"Fail writing file %ls: %ls", dest, getLastErrorText().c_str());
				return failAndDeleteDest();
			}
			pos += res;
		}
		written += u64(size);
	}

	// Copy permission bits (this is what carries the readonly attribute and executable bits)
	if (fchmod(destHandle, sourceStat.st_mode & 07777) != 0)
	{
		setLastErrorFromErrno(errno);
		logErrorf(L"Failed to set permissions on %ls: %ls", dest, getLastErrorText().c_str());
		return failAndDeleteDest();
	}

	#if defined(__APPLE__)
	if (sourceStat.st_flags & UF_HIDDEN)
		fchflags(destHandle, UF_HIDDEN);
	#endif

	if (!setFileLastWriteTime(dest, destFile, sourceInfo.lastWriteTime, ioStats))
		return failAndDeleteDest();

	outBytesCopied = written;
	return result;
	#endif
}

bool deleteFile(const wchar_t* fullPath, IOStats& ioStats, bool errorOnMissingFile)
{
	++ioStats.deleteFileCount;
	TimerScope _(ioStats.deleteFileTime);

	#if defined(_WIN32)
	WString tempBuffer;
	fullPath = convertToShortPath(fullPath, tempBuffer);
	if (DeleteFileW(fullPath) != 0)
		return true;

	uint error = GetLastError();
	if (!isError(error, errorOnMissingFile))
		return true;

	if (ERROR_FILE_NOT_FOUND == error)
	{
		logErrorf(L"File not found. Failed to delete file %ls", fullPath);
		return false;
	}
	logErrorf(L"Failed to delete file %ls. Reason: %ls", fullPath, getErrorText(error).c_str());
	return false;
	#else
	if (unlink(toNativePath(fullPath).c_str()) == 0)
		return true;

	setLastErrorFromErrno(errno);
	uint error = GetLastError();
	if (!isError(error, errorOnMissingFile))
		return true;

	if (ERROR_FILE_NOT_FOUND == error)
	{
		logErrorf(L"File not found. Failed to delete file %ls", fullPath);
		return false;
	}
	logErrorf(L"Failed to delete file %ls. Reason: %ls", fullPath, getErrorText(error).c_str());
	return false;
	#endif
}

bool moveFile(const wchar_t* source, const wchar_t* dest, IOStats& ioStats)
{
	++ioStats.moveFileCount;
	TimerScope _(ioStats.moveFileTime);
	#if defined(_WIN32)
	if (MoveFileExW(source, dest, MOVEFILE_REPLACE_EXISTING))
		return true;
	#else
	if (rename(toNativePath(source).c_str(), toNativePath(dest).c_str()) == 0)
		return true;
	setLastErrorFromErrno(errno);
	#endif
	logErrorf(L"Failed to move file from %ls to %ls. Reason: %ls", source, dest, getLastErrorText().c_str());
	return false;
}

bool setFileWritable(const wchar_t* fullPath, bool writable)
{
	#if defined(_WIN32)
	WString temp;
	fullPath = convertToShortPath(fullPath, temp);

	DWORD dest_original_attr = GetFileAttributesW(fullPath);
	if (dest_original_attr != INVALID_FILE_ATTRIBUTES && GetLastError() != ERROR_FILE_NOT_FOUND)
	{
		if (writable)
		{
			if ((dest_original_attr & FILE_ATTRIBUTE_READONLY) == FILE_ATTRIBUTE_READONLY)
			{
				return SetFileAttributesW(fullPath, dest_original_attr & ~FILE_ATTRIBUTE_READONLY);
			}
			else
			{
				// Already writable.  Don't need to do anything.
				return true;
			}
		}
		else
		{
			if ((dest_original_attr & FILE_ATTRIBUTE_READONLY) != FILE_ATTRIBUTE_READONLY)
			{
				return SetFileAttributesW(fullPath, dest_original_attr & FILE_ATTRIBUTE_READONLY);
			}
			else
			{
				// Already readonly.  Don't need to do anything.
				return true;
			}
		}
	}
	else
	{
		// File doesn't exist.  Just return true.  We only call this function to test if it is OK to call
		// CreateFileW next to create a file.
		return true;
	}
	#else
	return setFileWritableNative(toNativePath(fullPath), writable);
	#endif
}

bool setFileHidden(const wchar_t* fullPath, bool hidden)
{
#if defined(_WIN32)
	WString temp;
	fullPath = convertToShortPath(fullPath, temp);
	return SetFileAttributesW(fullPath, hidden ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL) != 0;
#else
	return setNativeHiddenFlag(toNativePath(fullPath), hidden);
#endif
}

void convertSlashToBackslash(wchar_t* path)
{
	convertSlashToBackslash(path, wcslen(path));
}

void convertSlashToBackslash(wchar_t* path, size_t size)
{
	for (uint i=0; i!=size; ++i, ++path)
		if (*path == L'/')
			*path = L'\\';
}

void convertSlashToBackslash(char* path)
{
	convertSlashToBackslash(path, strlen(path));
}

void convertSlashToBackslash(char* path, size_t size)
{
	for (uint i=0; i!=size; ++i, ++path)
		if (*path == '/')
			*path = '\\';
}

u64 getTime()
{
	#if defined(_WIN32)
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);

	LARGE_INTEGER li;
	li.LowPart = ft.dwLowDateTime;
	li.HighPart = ft.dwHighDateTime;
	return (li.QuadPart - 116444736000000000LL);
	#else
	// Same unit and epoch as the windows version (100 nanoseconds since 1970)
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return u64(ts.tv_sec) * 10000000ull + u64(ts.tv_nsec) / 100;
#endif
}

bool equalsIgnoreCase(const wchar_t* a, const wchar_t* b)
{
	return _wcsicmp(a, b) == 0;
}

bool lessIgnoreCase(const wchar_t* a, const wchar_t* b)
{
	return _wcsicmp(a, b) < 0;
}

// Windows and macOS (by default) have case-insensitive file systems, Linux is case-sensitive
#if defined(_WIN32) || defined(__APPLE__)
#define EACOPY_CASE_INSENSITIVE_PATHS 1
#else
#define EACOPY_CASE_INSENSITIVE_PATHS 0
#endif

bool pathEquals(const wchar_t* a, const wchar_t* b)
{
	return EACOPY_CASE_INSENSITIVE_PATHS ? _wcsicmp(a, b) == 0 : wcscmp(a, b) == 0;
}

bool pathLess(const wchar_t* a, const wchar_t* b)
{
	return EACOPY_CASE_INSENSITIVE_PATHS ? _wcsicmp(a, b) < 0 : wcscmp(a, b) < 0;
}

bool pathStartsWith(const wchar_t* str, const wchar_t* prefix, size_t prefixLen)
{
	return EACOPY_CASE_INSENSITIVE_PATHS ? _wcsnicmp(str, prefix, prefixLen) == 0 : wcsncmp(str, prefix, prefixLen) == 0;
}

#if !defined(_WIN32)
bool wildcardMatch(const wchar_t* str, const wchar_t* pattern, const wchar_t* patternEnd)
{
	auto charEquals = [](wchar_t a, wchar_t b) { return EACOPY_CASE_INSENSITIVE_PATHS ? towlower(a) == towlower(b) : a == b; };

	// Iterative matching with backtracking to the last '*'
	const wchar_t* starPattern = nullptr;
	const wchar_t* starStr = nullptr;
	while (*str)
	{
		if (pattern != patternEnd && *pattern == L'*')
		{
			starPattern = ++pattern;
			starStr = str;
		}
		else if (pattern != patternEnd && (*pattern == L'?' || charEquals(*pattern, *str)))
		{
			++pattern;
			++str;
		}
		else if (starPattern)
		{
			pattern = starPattern;
			str = ++starStr;
		}
		else
			return false;
	}
	while (pattern != patternEnd && *pattern == L'*')
		++pattern;
	return pattern == patternEnd;
}
#endif

bool pathMatchSpec(const wchar_t* path, const wchar_t* spec)
{
	#if defined(_WIN32)
	return PathMatchSpecW(path, spec) != 0;
	#else
	// Same semantics as PathMatchSpecW: multiple patterns can be separated by ';' and "*.*" matches everything
	while (*spec)
	{
		while (*spec == L' ')
			++spec;
		const wchar_t* end = spec;
		while (*end && *end != L';')
			++end;
		const wchar_t* trimmedEnd = end;
		while (trimmedEnd != spec && trimmedEnd[-1] == L' ')
			--trimmedEnd;

		size_t len = size_t(trimmedEnd - spec);
		if (len == 3 && wcsncmp(spec, L"*.*", 3) == 0)
			return true;
		if (len && wildcardMatch(path, spec, trimmedEnd))
			return true;

		spec = *end ? end + 1 : end;
	}
	return false;
	#endif
}

bool startsWithIgnoreCase(const wchar_t* str, const wchar_t* substr)
{
	#if defined(_WIN32)
	return StrStrIW(str, substr) == str;
	#else
	size_t strLen = wcslen(str);
	size_t substrLen = wcslen(substr);
	if (strLen < substrLen)
		return false;
	return wcsncasecmp(str, substr, substrLen) == 0;
	#endif
}

WString getErrorText(uint error)
{
	#if defined(_WIN32)
	uint dwRet;
	wchar_t* lpszTemp = NULL;

	dwRet = FormatMessageW( FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |FORMAT_MESSAGE_ARGUMENT_ARRAY,
							NULL, error, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), (LPWSTR)&lpszTemp, 0, NULL);

	if (!lpszTemp)
		return WString();

	// Remove line feed in the end
	if (dwRet > 0 && lpszTemp[dwRet-1] == L'\n')
		lpszTemp[--dwRet] = 0;
	if (dwRet > 0 && lpszTemp[dwRet-1] == L'\r')
		lpszTemp[--dwRet] = 0;

	WString res = lpszTemp;
	LocalFree((HLOCAL)lpszTemp);
	return std::move(res);
	#else
	if (int err = errorToErrno(error))
		return toWString(strerror(err));
	wchar_t buffer[128];
	swprintf(buffer, 128, L"Error %u", error);
	return WString(buffer);
	#endif
}

WString	getErrorText(const wchar_t* resourceName, uint error)
{
	WString errorText = getErrorText(error);
	if (error == ERROR_SHARING_VIOLATION)
	{
		WString processes = getProcessesUsingResource(resourceName);
		if (!processes.empty())
			return L"Already in use by " + processes;
	}

	return getErrorText(error);
}

WString getLastErrorText()
{
	return getErrorText(GetLastError());
}

WString getProcessesUsingResource(const wchar_t* resourceName)
{
	#if defined(_WIN32)
	uint dwSession;
	WCHAR szSessionKey[CCH_RM_SESSION_KEY+1] = { 0 };
	if (uint dwError = RmStartSession(&dwSession, 0, szSessionKey))
		return L"";
	ScopeGuard sessionGuard([&]() { RmEndSession(dwSession); });

	if (uint dwError = RmRegisterResources(dwSession, 1, &resourceName, 0, NULL, 0, NULL))
		return L"";

	WString result;

	uint dwReason;
	UINT nProcInfoNeeded;
	UINT nProcInfo = 10;
	RM_PROCESS_INFO rgpi[10];
	if (uint dwError = RmGetList(dwSession, &nProcInfoNeeded, &nProcInfo, rgpi, &dwReason))
		return L"";

	for (uint i = 0; i < nProcInfo; i++)
	{
		HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, rgpi[i].Process.dwProcessId);
		if (hProcess == InvalidFileHandle)
			continue;
		ScopeGuard processGuard([&]() { CloseHandle(hProcess); });

		FILETIME ftCreate, ftExit, ftKernel, ftUser;
		if (!GetProcessTimes(hProcess, &ftCreate, &ftExit, &ftKernel, &ftUser) && CompareFileTime(&rgpi[i].Process.ProcessStartTime, &ftCreate) == 0)
			continue;
		WCHAR sz[MaxPath];
		uint cch = MaxPath;
		if (!QueryFullProcessImageNameW(hProcess, 0, sz, &cch))
			continue;

		if (!result.empty())
			result += L", ";
		result += sz;
	}

	return std::move(result);
	#else
	return WString();
	#endif
}

WString toPretty(u64 bytes, uint alignment)
{
	auto fmtValue = [](u64 v) -> float { auto d = (double)v; int it = 3; while (d > 1000.0 && it--) d /= 1000.0; return (float)d; };
	auto fmtSuffix = [](u64 v) -> const wchar_t* { return v > 1000*1000*1000 ? L"g" : (v > 1000*1000 ? L"m" : (v > 1000 ? L"k" : L"b")); };
	float value = fmtValue(bytes);
	const wchar_t* suffix = fmtSuffix(bytes);

	wchar_t buffer[128];
	wchar_t* dest = buffer + 64;

	StringCbPrintfW(dest, 64, L"%.1f%ls", value, suffix);

	uint len = (uint)wcslen(dest);
	while (len <= alignment)
	{
		--dest;
		*dest = L' ';
		++len;
	}
	return dest;
}

WString toHourMinSec(u64 time, uint alignment)
{
	u64 timeMs = time / 10000;
	u64 timeSec = timeMs / 1000;
	u64 days = timeSec / (24*60*60);
	timeSec -= days * (24*60*60);
	u64 hours = timeSec / (60*60);
	timeSec -= hours * (60*60);
	u64 minutes = timeSec / (60);
	timeSec -= minutes * (60);
	u64 seconds = timeSec;

	wchar_t buffer[128];
	wchar_t* dest = buffer + 64;

	if (timeMs < 100)
	{

		StringCbPrintfW(dest, 64, L"%ums", uint(timeMs));
	}
	else
	if (timeMs < 60*1000)
	{

		StringCbPrintfW(dest, 64, L"%.2fs", float(timeMs)/1000.0f);
	}
	else if (!days)
	{
		StringCbPrintfW(dest, 64, L"%02u:%02u:%02u", uint(hours), uint(minutes), uint(seconds));
	}
	else
	{
		wchar_t* printfDest = dest;
		itow((int)days, printfDest, 64);
		wcscat_s(printfDest, 64, L"d ");
		printfDest += wcslen(printfDest);

		StringCbPrintfW(printfDest, 64, L"%02u:%02u", uint(hours), uint(minutes));
	}

	uint len = (uint)wcslen(dest);
	while (len <= alignment)
	{
		--dest;
		*dest = L' ';
		++len;
	}

	return dest;
}

#if defined(_WIN32)
String toString(const wchar_t* str)
{
	using convert_type = std::codecvt_utf8<wchar_t>;
	return std::wstring_convert<convert_type, wchar_t>().to_bytes( str );
}

WString toWString(const char* str)
{
	return WString(str, str + strlen(str));
}
#else
// UTF-8 <-> UTF-32. File names on Linux are just bytes and are not required to be valid UTF-8, so bytes that are not
// part of a valid sequence are mapped to U+DC80..U+DCFF and back again (same idea as Python's "surrogateescape").
// This makes the round trip lossless for any file name.
String toString(const wchar_t* str)
{
	String out;
	for (; *str; ++str)
	{
		uint32_t c = uint32_t(*str);
		if (c >= 0xDC80 && c <= 0xDCFF)
			out += char(c - 0xDC00);
		else if (c < 0x80)
			out += char(c);
		else if (c < 0x800)
		{
			out += char(0xC0 | (c >> 6));
			out += char(0x80 | (c & 0x3F));
		}
		else if (c < 0x10000)
		{
			out += char(0xE0 | (c >> 12));
			out += char(0x80 | ((c >> 6) & 0x3F));
			out += char(0x80 | (c & 0x3F));
		}
		else if (c <= 0x10FFFF)
		{
			out += char(0xF0 | (c >> 18));
			out += char(0x80 | ((c >> 12) & 0x3F));
			out += char(0x80 | ((c >> 6) & 0x3F));
			out += char(0x80 | (c & 0x3F));
		}
		else
			out += '?';
	}
	return out;
}

WString toWString(const char* str)
{
	WString out;
	auto s = (const u8*)str;
	while (*s)
	{
		u8 b = *s;
		uint32_t c;
		int len;
		if (b < 0x80) { c = b; len = 1; }
		else if (b >= 0xC2 && b <= 0xDF) { c = b & 0x1F; len = 2; }
		else if (b >= 0xE0 && b <= 0xEF) { c = b & 0x0F; len = 3; }
		else if (b >= 0xF0 && b <= 0xF4) { c = b & 0x07; len = 4; }
		else { out += wchar_t(0xDC00 + b); ++s; continue; }

		bool valid = true;
		for (int i = 1; i < len; ++i)
		{
			if ((s[i] & 0xC0) != 0x80) { valid = false; break; }
			c = (c << 6) | (s[i] & 0x3F);
		}
		// Reject overlong encodings, surrogates and values above U+10FFFF
		if (valid && ((len == 3 && c < 0x800) || (len == 4 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c <= 0xDFFF)))
			valid = false;

		if (!valid)
		{
			out += wchar_t(0xDC00 + b);
			++s;
			continue;
		}
		out += wchar_t(c);
		s += len;
	}
	return out;
}
#endif

void itow(int value, wchar_t* dst, uint dstCapacity)
{
	#if defined(_WIN32)
	_itow_s(value, dst, dstCapacity, 10);
	#else
	swprintf(dst, dstCapacity, L"%d", value);
	#endif
}

int stringEquals(const wchar_t* a, const wchar_t* b) { return wcscmp(a, b) == 0; }
int	stringEquals(const char* a, const char* b) { return strcmp(a, b) == 0; }
#if defined(_WIN32)
bool stringCopy(wchar_t* dest, uint destCapacity, const wchar_t* source) { return wcscpy_s(dest, destCapacity, source) == 0; }
#else
bool stringCopy(wchar_t* dest, uint destCapacity, const wchar_t* source)
{
	size_t len = wcslen(source);
	if (len >= destCapacity)
	{
		if (destCapacity)
			dest[0] = 0;
		return false;
	}
	wmemcpy(dest, source, len + 1);
	return true;
}
#endif
WString getVersionString(uint major, uint minor, bool isDebug)
{
	wchar_t buffer[64];
	StringCbPrintfW(buffer, 64, L"%u.%02u%ls", major, minor, isDebug ? L" DBG" : L"");
	return buffer;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool
FileKey::operator<(const FileKey& o) const
{
	// Sort by name first (we need this for delta-copy)
	int cmp = wcscmp(name.c_str(), o.name.c_str());
	if (cmp != 0)
		return cmp < 0;

	// Sort by write time first (we need this for delta-copy)
	u64 time = (u64(lastWriteTime.dwHighDateTime) << 32) | lastWriteTime.dwLowDateTime;
	u64 otherTime = (u64(o.lastWriteTime.dwHighDateTime) << 32) | o.lastWriteTime.dwLowDateTime;
	if (time != otherTime)
		return time < otherTime;

	return fileSize < o.fileSize;
}

FileDatabase::FileRec
FileDatabase::getRecord(const FileKey& key)
{
	ScopedCriticalSection cs(m_filesCs);
	auto findIt = m_files.find(key);
	if (findIt != m_files.end())
		return findIt->second;
	return FileRec();
}

FileDatabase::FileRec
FileDatabase::getRecord(const Hash& hash)
{
	auto findIt = m_fileHashes.find(hash);
	if (findIt != m_fileHashes.end())
		return *findIt->second;
	return {};
}

uint
FileDatabase::getHistorySize()
{
	ScopedCriticalSection cs(m_filesCs);
	return (uint)m_files.size();
}

bool
FileDatabase::findFileForDeltaCopy(WString& outFile, const FileKey& key)
{
	ScopedCriticalSection cs(m_filesCs);
	FileKey searchKey { key.name, 0, 0 };
	auto searchIt = m_files.lower_bound(searchKey);
	while (searchIt != m_files.end())
	{
		if (searchIt->first.name != key.name)
			return false;
		outFile = searchIt->second.name;
		return true;
	}
	return false;
}

void
FileDatabase::addToFilesHistory(const FileKey& key, const Hash& hash, const WString& fullFileName)
{
	ScopedCriticalSection cs(m_filesCs);
	auto insres = m_files.insert({key, FileRec()});
	if (!insres.second)
		m_filesHistory.erase(insres.first->second.historyIt);
	m_filesHistory.push_back(key);
	FileRec& rec = insres.first->second;
	rec.name = fullFileName;
	rec.hash = hash;
	rec.historyIt = --m_filesHistory.end();
	if (isValid(hash))
		m_fileHashes[hash] = &rec;
}

void
FileDatabase::removeFileHistory(const FileKey& key)
{
	ScopedCriticalSection cs(m_filesCs);
	auto findIt = m_files.find(key);
	if (findIt == m_files.end())
		return;
	FileRec& rec = findIt->second;
	m_filesHistory.erase(rec.historyIt);
	m_fileHashes.erase(rec.hash);
	m_files.erase(findIt);
}

uint
FileDatabase::garbageCollect(uint maxHistory)
{
	ScopedCriticalSection cs(m_filesCs);
	if (m_filesHistory.size() < maxHistory)
		return 0;
	uint removeCount = (uint)m_filesHistory.size() - maxHistory;
	uint it = removeCount;
	while (it--)
	{
		auto findIt = m_files.find(m_filesHistory.front());
		auto hashFindIt = m_fileHashes.find(findIt->second.hash);
		if (hashFindIt->second == &findIt->second)
			m_fileHashes.erase(hashFindIt);
		m_files.erase(findIt);
		m_filesHistory.pop_front();
	}
	return removeCount;
}

bool
FileDatabase::primeDirectory(const WString& directory, IOStats& ioStats, bool useRelativePath, bool flush)
{
	ScopedCriticalSection cs(m_primeDirsCs);
	m_primeDirs.push_back({directory, useRelativePath ? uint(directory.size()) : 0u});
	if (!flush)
		return true;
	while (primeUpdate(ioStats))
		;
	return true;
}

bool
FileDatabase::primeUpdate(IOStats& ioStats)
{
	PrimeDirRec rec;
	m_primeDirsCs.scoped([&]()
		{
			if (!m_primeDirs.empty())
			{
				rec = std::move(m_primeDirs.front());
				m_primeDirs.pop_front();
				++m_primeActive;
			}
		});

	// If no new directory queued
	if (rec.directory.empty())
		return false;

	ScopeGuard activeGuard([this]()
		{
			m_primeDirsCs.scoped([this]() { --m_primeActive; });
		});

    FindFileData fd; 
    WString searchStr = rec.directory + L"*.*";
	FindFileHandle fh = findFirstFile(searchStr.c_str(), fd, ioStats);
    if(fh == InvalidFileHandle)
	{
		logErrorf(L"FindFirstFile failed with search string %ls", searchStr.c_str());
		return false;
	}

	ScopeGuard _([&]() { findClose(fh, ioStats); });
    do
	{
		FileInfo fileInfo;
		uint attr = getFileInfo(fileInfo, fd);

		const wchar_t* fileName = getFileName(fd);
		if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			if (isDotOrDotDot(fileName))
				continue;
			ScopedCriticalSection cs(m_primeDirsCs);
			m_primeDirs.push_back({rec.directory + fileName + L'\\', rec.rootLen});
		}
		else
		{
			Hash hash; // TODO: Should use hashes also calculate hash for files?
			WString fullPath = rec.directory + fileName;
			if (rec.rootLen)
				fileName = fullPath.c_str() + rec.rootLen;
			addToFilesHistory({ fileName, fileInfo.lastWriteTime, fileInfo.fileSize }, hash, fullPath);
		}
	} 
	while(findNextFile(fh, fd, ioStats)); 

	uint error = GetLastError();
	if (error != ERROR_NO_MORE_FILES)
	{
		logErrorf(L"FindNextFile failed for %ls: %ls", searchStr.c_str(), getErrorText(error).c_str());
		return false;
	}

	return true;
}

bool
FileDatabase::primeWait(IOStats& ioStats)
{
	while (true)
	{
		if (primeUpdate(ioStats))
			continue;
		ScopedCriticalSection cs(m_primeDirsCs);
		if (m_primeActive == 0 && m_primeDirs.empty())
			break;
	}
	return true;
}

constexpr u8 linkDbCookie[] = "eacopydb003";

void
FileDatabase::readFile(const wchar_t* fullPath, IOStats& ioStats)
{
	Log dummyLog;
	LogContext mutedLog(dummyLog);
	mutedLog.mute();

	FileHandle handle;
	if (!openFileRead(fullPath, handle, ioStats, true))
		return;
	ScopeGuard fileGuard([&]() { closeFile(fullPath, handle, AccessType_Read, ioStats); });

	u64 read = 0;
	u8 readCookie[sizeof(linkDbCookie)];
	if (!eacopy::readFile(fullPath, handle, readCookie, sizeof(readCookie), read, ioStats))
	{
		logInfof(L"Failed to read file database cookie from %ls", fullPath);
		return;
	}
	if (memcmp(readCookie, linkDbCookie, sizeof(readCookie)) != 0)
	{
		logInfof(L"File database cookie mismatch %ls", fullPath);
		return;
	}

	ScopeGuard databaseFailGuard([&]() { logInfof(L"Failed to read complete file database (mismatch %ls", fullPath); });


	while (true)
	{
		u64 read = 0;

		u16 fullNameLen;
		if (!eacopy::readFile(fullPath, handle, &fullNameLen, sizeof(fullNameLen), read, ioStats) || read != sizeof(fullNameLen))
			return;

		if (fullNameLen == 0) // Terminator
		{
			databaseFailGuard.cancel();
			return;
		}

		uint fullNameChars = fullNameLen / sizeof(wchar_t);
		if (fullNameLen % sizeof(wchar_t) != 0 || fullNameChars + 1 >= MaxPath)
			return;

		u16 keyLen;
		if (!eacopy::readFile(fullPath, handle, &keyLen, sizeof(keyLen), read, ioStats) || read != sizeof(keyLen))
			return;

		wchar_t nameBuffer[MaxPath];
		if (!eacopy::readFile(fullPath, handle, nameBuffer, fullNameLen, read, ioStats) || read != fullNameLen)
			return;

		nameBuffer[fullNameChars] = 0;
		WString fullFileName = nameBuffer;
		if (keyLen > fullFileName.size())
			return;

		const wchar_t* fileName = fullFileName.c_str() + fullFileName.size() - keyLen;

		FileKey key { fileName };

		if (!eacopy::readFile(fullPath, handle, &key.fileSize, sizeof(key.fileSize), read, ioStats) || read != sizeof(key.fileSize))
			return;
		if (!eacopy::readFile(fullPath, handle, &key.lastWriteTime, sizeof(key.lastWriteTime), read, ioStats) || read != sizeof(key.lastWriteTime))
			return;

		Hash hash;
		if (!eacopy::readFile(fullPath, handle, &hash, sizeof(hash), read, ioStats) || read != sizeof(hash))
			return;

		addToFilesHistory(key, hash, fullFileName);
	}
}

void
FileDatabase::writeFile(const wchar_t* fullPath, IOStats& ioStats)
{
	FileHandle handle;
	if (!openFileWrite(fullPath, handle, ioStats, true))
		return;
	ScopeGuard fileGuard([&]() { closeFile(fullPath, handle, AccessType_Write, ioStats); });

	if (!eacopy::writeFile(fullPath, handle, linkDbCookie, sizeof(linkDbCookie), ioStats))
		return;

	// Write in history order, oldest should be first so it gets picked up in the same way
	for (auto& key : m_filesHistory)
	{
		auto findIt = m_files.find(key);
		WString& fullFileName = findIt->second.name;
		Hash hash = findIt->second.hash;

		u16 nameLen = u16(fullFileName.size() * sizeof(wchar_t));
		if (!eacopy::writeFile(fullPath, handle, &nameLen, sizeof(nameLen), ioStats))
			return;
		u16 keyLen = key.name.size();
		if (!eacopy::writeFile(fullPath, handle, &keyLen, sizeof(keyLen), ioStats))
			return;
		if (!eacopy::writeFile(fullPath, handle, fullFileName.c_str(), nameLen, ioStats))
			return;
		if (!eacopy::writeFile(fullPath, handle, &key.fileSize, sizeof(key.fileSize), ioStats))
			return;
		if (!eacopy::writeFile(fullPath, handle, &key.lastWriteTime, sizeof(key.lastWriteTime), ioStats))
			return;
		if (!eacopy::writeFile(fullPath, handle, &hash, sizeof(hash), ioStats))
			return;
	}

	// Terminator
	u16 nameLen = 0;
	if (!eacopy::writeFile(fullPath, handle, &nameLen, sizeof(nameLen), ioStats))
		return;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

HashContext::HashContext(u64& time, u64& count)
:	m_time(time)
,	m_count(count)
{
}

bool
HashContext::init()
{
	TimerScope _(m_time); // Skip these since they makes the user think hashing happens when it is not
	#if defined(_WIN32)
	if (CryptAcquireContext(&(HCRYPTPROV&)m_handle, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
		return true;
	logErrorf(L"CryptAcquireContext failed: %ls", getLastErrorText().c_str());
	return false;
	#else
	m_handle = (void*)1; // No context needed
	return true;
	#endif
}

HashContext::~HashContext()
{
	if (!m_handle)
		return;
	TimerScope _(m_time); // Skip these since they makes the user think hashing happens when it is not
	#if defined(_WIN32)
	CryptReleaseContext((HCRYPTPROV&)m_handle, 0);
	#endif
}

HashBuilder::HashBuilder(HashContext& c) : m_context(c)
{
	if (!m_context.m_handle)
		m_context.init();

	++m_context.m_count;
	TimerScope _(m_context.m_time);

	#if defined(_WIN32)
	if (!CryptCreateHash((HCRYPTPROV&)m_context.m_handle, CALG_MD5, 0, 0, &(HCRYPTHASH&)m_handle))
		logErrorf(L"CryptCreateHash failed: %ls", getLastErrorText().c_str());
	#else
	m_handle = new Md5Context();
	#endif
}

HashBuilder::~HashBuilder()
{
	TimerScope _(m_context.m_time);
	#if defined(_WIN32)
	CryptDestroyHash((HCRYPTHASH&)m_handle);
	#else
	delete (Md5Context*)m_handle;
	#endif
}

bool
HashBuilder::add(u8* data, u64 size)
{
	TimerScope _(m_context.m_time);
	#if defined(_WIN32)
	if (CryptHashData((HCRYPTHASH&)m_handle, data, size, 0))
		return true;
	logErrorf(L"CryptHashData failed: %ls", getLastErrorText().c_str());
	return false;
	#else
	md5Update(*(Md5Context*)m_handle, data, size);
	return true;
	#endif
}

bool
HashBuilder::getHash(Hash& outHash)
{
	TimerScope _(m_context.m_time);
	#if defined(_WIN32)
	DWORD cbHash = sizeof(Hash);
	if (CryptGetHashParam((HCRYPTHASH&)m_handle, HP_HASHVAL, (BYTE*)&outHash, &cbHash, 0))
		return true;
	logErrorf(L"CryptGetHashParam failed: %ls", getLastErrorText().c_str());
	return false;
	#else
	static_assert(sizeof(Hash) == 16, "Hash must hold an MD5 digest");
	u8 digest[16];
	md5Final(*(Md5Context*)m_handle, digest);
	memcpy(&outHash, digest, sizeof(digest));
	return true;
	#endif
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

} // namespace eacopy

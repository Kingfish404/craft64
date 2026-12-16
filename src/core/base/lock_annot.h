#ifndef C64_LOCK_ANNOT_H
#define C64_LOCK_ANNOT_H

#include <pthread.h>

#ifdef __clang__
#define C64_CAPABILITY(x) __attribute__((capability(x)))
#define C64_GUARDED_BY(x) __attribute__((guarded_by(x)))
#define C64_PT_GUARDED_BY(x) __attribute__((pt_guarded_by(x)))
#define C64_REQUIRES(...) __attribute__((requires_capability(__VA_ARGS__)))
#define C64_REQUIRES_SHARED(...) __attribute__((requires_shared_capability(__VA_ARGS__)))
#define C64_ACQUIRE(...) __attribute__((acquire_capability(__VA_ARGS__)))
#define C64_ACQUIRE_SHARED(...) __attribute__((acquire_shared_capability(__VA_ARGS__)))
#define C64_RELEASE(...) __attribute__((release_capability(__VA_ARGS__)))
#define C64_RELEASE_SHARED(...) __attribute__((release_shared_capability(__VA_ARGS__)))
#define C64_ASSERT_EXCLUSIVE(...) __attribute__((assert_capability(__VA_ARGS__)))
#define C64_EXCLUDES(...) __attribute__((locks_excluded(__VA_ARGS__)))
#define C64_NO_THREAD_SAFETY_ANALYSIS __attribute__((no_thread_safety_analysis))
#else
#define C64_CAPABILITY(x)
#define C64_GUARDED_BY(x)
#define C64_PT_GUARDED_BY(x)
#define C64_REQUIRES(...)
#define C64_REQUIRES_SHARED(...)
#define C64_ACQUIRE(...)
#define C64_ACQUIRE_SHARED(...)
#define C64_RELEASE(...)
#define C64_RELEASE_SHARED(...)
#define C64_ASSERT_EXCLUSIVE(...)
#define C64_EXCLUDES(...)
#define C64_NO_THREAD_SAFETY_ANALYSIS
#endif

/* Older Clang C frontends cannot resolve a sibling field in an attribute.
	Function contracts and guards naming global locks still work there. */
#if defined(__clang__) && __clang_major__ < 23
#define C64_MEMBER_GUARDED_BY(x)
#define C64_MEMBER_PT_GUARDED_BY(x)
#else
#define C64_MEMBER_GUARDED_BY(x) C64_GUARDED_BY(x)
#define C64_MEMBER_PT_GUARDED_BY(x) C64_PT_GUARDED_BY(x)
#endif

/* Typedefs keep the pthread layout, initializers and calling convention.
	The pthread implementation is opaque to Clang's capability analysis. */
typedef pthread_mutex_t c64_mutex C64_CAPABILITY("mutex");
#ifdef PTHREAD_RWLOCK_INITIALIZER
typedef pthread_rwlock_t c64_rwlock C64_CAPABILITY("rwlock");
#endif

static inline void c64_mutex_lock(c64_mutex *lock)
		C64_ACQUIRE(*lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	pthread_mutex_lock(lock);
}

static inline void c64_mutex_unlock(c64_mutex *lock)
		C64_RELEASE(*lock) C64_NO_THREAD_SAFETY_ANALYSIS {
	pthread_mutex_unlock(lock);
}

/* For lifetime transitions where the caller has proved sole ownership.
	This annotation does not acquire the mutex or perform a runtime check. */
static inline void c64_mutex_sole_owner(const c64_mutex *lock) C64_ASSERT_EXCLUSIVE(*lock) {
	(void)lock;
}

#endif

#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <limits.h>
#ifdef __motor__
#include <moto_rt.h>
#endif

_Atomic int dtors_entered = 0;
pthread_key_t key3;

static void dtor1(void *arg) {
	(void)arg;
	dtors_entered++;

	// Set the key during destruction to trigger dtor2 (as it only runs if
	// the key value is non-NULL).
	assert(!pthread_setspecific(key3, &key3));
	assert(pthread_getspecific(key3) == &key3);
}

static void dtor2(void *arg) {
	(void)arg;
	dtors_entered++;
}

static void *worker1(void *arg) {
	(void)arg;

	pthread_key_t key1, key2;
	assert(!pthread_key_create(&key1, NULL));
	assert(!pthread_key_create(&key2, dtor1));
	assert(!pthread_key_create(&key3, dtor2));

	assert(!pthread_setspecific(key1, &key1));
	assert(pthread_getspecific(key1) == &key1);

	assert(!pthread_setspecific(key2, &key2));
	assert(pthread_getspecific(key2) == &key2);

	pthread_exit(0);
	return NULL;
}

static void dtor3(void *arg) {
	(void)arg;

	// Make sure that we can create and destroy keys inside the dtor.
	pthread_key_t dtorKey;
	assert(!pthread_key_create(&dtorKey, NULL));

	assert(!pthread_setspecific(dtorKey, &dtorKey));
	assert(pthread_getspecific(dtorKey) == &dtorKey);

	assert(!pthread_key_delete(dtorKey));
}

static void *worker2(void *arg) {
	(void)arg;

	pthread_key_t key;
	assert(!pthread_key_create(&key, dtor3));

	assert(!pthread_setspecific(key, &key));
	assert(pthread_getspecific(key) == &key);

	pthread_exit(0);
	return NULL;
}

static pthread_key_t repeat_key;

static void repeat_dtor(void *arg) {
	int *calls = arg;
	assert(pthread_getspecific(repeat_key) == NULL);
	++*calls;
	if (*calls == 1)
		assert(!pthread_setspecific(repeat_key, calls));
}

static void *set_repeat_key(void *arg) {
	assert(pthread_getspecific(repeat_key) == NULL);
	assert(!pthread_setspecific(repeat_key, NULL));
	assert(!pthread_setspecific(repeat_key, arg));
	assert(pthread_getspecific(repeat_key) == arg);
	return NULL;
}

static pthread_key_t local_key;
static _Thread_local int local_value;

static void local_dtor(void *arg) {
	// The thread's own thread-local storage is still in place.
	*(int *)arg = local_value;
}

static void *set_local_key(void *arg) {
	local_value = 42;
	assert(!pthread_setspecific(local_key, arg));
	return NULL;
}

#ifdef __motor__
// What clang registers the destructor of a C++ thread_local object with.
int __cxa_thread_atexit(void (*dtor)(void *), void *obj, void *dso_symbol);

static pthread_key_t late_key;
static pthread_key_t plain_key, scheduling_key;

struct foreign_state {
	int repeat_calls;
	int local_seen;
	int late_calls;
	int early_calls;
	int plain_seen;
	size_t runtime_key;
	pthread_t self;
};

static void scheduled(void *arg) {
	// The value of a key without a destructor is there for as long as
	// anything runs on the thread, this included.
	*(int *)arg = pthread_getspecific(plain_key) == &plain_key;
}

static void scheduling_dtor(void *arg) {
	// A key destructor can leave work for the thread's other destructors.
	assert(!__cxa_thread_atexit(scheduled, arg, NULL));
}

static void *set_scheduling_key(void *arg) {
	assert(!pthread_setspecific(plain_key, &plain_key));
	assert(!pthread_setspecific(scheduling_key, arg));
	return NULL;
}

static pthread_key_t awaited_key;
static size_t waiting_key;
static int awaited_calls, waiting_calls;

static void awaited_dtor(void *arg) {
	(void)arg;
	++awaited_calls;
}

static void waiting_dtor(void *arg) {
	// Key destructors take turns with the thread's other destructors: one
	// that puts itself back until a key destructor has run gets there.
	assert(++waiting_calls < PTHREAD_DESTRUCTOR_ITERATIONS);
	if (!awaited_calls)
		moto_rt_tls_set(waiting_key, arg);
}

static void late_waiting_dtor(void *arg) {
	// On our second call, pthread cleanup has already scanned the plain key.
	if (waiting_calls == 1)
		assert(!pthread_setspecific(awaited_key, arg));
	waiting_dtor(arg);
}

static void late_set_worker(uint64_t arg) {
	(void)arg;
	assert(!pthread_setspecific(plain_key, &plain_key));
	moto_rt_tls_set(waiting_key, &plain_key);
}

static void late_dtor(void *arg) {
	++*(int *)arg;
}

static void set_late_key(void *arg) {
	struct foreign_state *state = arg;
	assert(pthread_equal(pthread_self(), state->self));
	assert(pthread_getspecific(late_key) == NULL);
	assert(!pthread_setspecific(late_key, &state->late_calls));
}

static void early_dtor(void *arg) {
	// Whatever the order of registration, the thread's pthread state outlasts
	// its other destructors: key values, cancellation type and identity.
	struct foreign_state *state = arg;
	int type;
	assert(pthread_getspecific(repeat_key) == &state->repeat_calls);
	assert(!pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &type));
	assert(type == PTHREAD_CANCEL_ASYNCHRONOUS);
	assert(pthread_equal(pthread_self(), state->self));
	++state->early_calls;
}

static void foreign_worker(uint64_t arg) {
	// Rust std creates its threads through this same Motor runtime entry point.
	struct foreign_state *state = (struct foreign_state *)(uintptr_t)arg;
	// Registered before the thread's first pthread call.
	assert(!__cxa_thread_atexit(early_dtor, state, NULL));
	set_repeat_key(&state->repeat_calls);
	set_local_key(&state->local_seen);
	set_scheduling_key(&state->plain_seen);
	assert(!pthread_setspecific(awaited_key, state));
	moto_rt_tls_set(waiting_key, state);
	assert(!pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL));
	state->self = pthread_self();
	// A later runtime destructor can be the next user of pthread keys.
	state->runtime_key = moto_rt_tls_create(set_late_key);
	moto_rt_tls_set(state->runtime_key, state);
}
#endif

int main() {
	// NOTE that the EINVAL return from pthread_setspecific is mlibc-specific,
	// POSIX specifies that accessing an invalid key is undefined behavior.

	assert(pthread_getspecific(PTHREAD_KEYS_MAX) == NULL);
	assert(pthread_setspecific(PTHREAD_KEYS_MAX, NULL) == EINVAL);

	pthread_key_t key;
	assert(!pthread_key_create(&key, NULL));
	assert(!pthread_setspecific(key, &key));
	assert(pthread_getspecific(key) == &key);
	assert(!pthread_key_delete(key));

	pthread_t thread;
	assert(!pthread_create(&thread, NULL, &worker1, NULL));
	assert(!pthread_join(thread, NULL));

	assert(pthread_getspecific(key) == NULL);
	assert(!pthread_setspecific(key, &key));
	assert(pthread_getspecific(key) == &key);

	assert(dtors_entered == 2);

	assert(!pthread_create(&thread, NULL, &worker2, NULL));
	assert(!pthread_join(thread, NULL));

	int parent_calls = 0, pthread_calls = 0;
	assert(!pthread_key_create(&repeat_key, repeat_dtor));
	assert(!pthread_setspecific(repeat_key, &parent_calls));
	assert(!pthread_key_create(&local_key, local_dtor));
	assert(!pthread_create(&thread, NULL, set_repeat_key, &pthread_calls));
#ifdef __motor__
	struct foreign_state state = {0};
	assert(!pthread_key_create(&late_key, late_dtor));
	assert(!pthread_key_create(&plain_key, NULL));
	assert(!pthread_key_create(&scheduling_key, scheduling_dtor));
	assert(!pthread_key_create(&awaited_key, awaited_dtor));
	waiting_key = moto_rt_tls_create(waiting_dtor);
	int64_t handle = moto_rt_thread_spawn(foreign_worker, 1 << 20, (uintptr_t)&state);
	assert(handle > 0);
	assert(!moto_rt_thread_join(handle));
	assert(state.repeat_calls == 2);
	assert(state.local_seen == 42);
	assert(state.late_calls == 1);
	assert(state.early_calls == 1);
	assert(state.plain_seen == 1);
	assert(awaited_calls == 1);
	moto_rt_tls_destroy(waiting_key);
	awaited_calls = waiting_calls = 0;
	waiting_key = moto_rt_tls_create(late_waiting_dtor);
	handle = moto_rt_thread_spawn(late_set_worker, 1 << 20, 0);
	assert(handle > 0);
	assert(!moto_rt_thread_join(handle));
	assert(awaited_calls == 1);
	moto_rt_tls_destroy(waiting_key);
	assert(!pthread_key_delete(awaited_key));
	moto_rt_tls_destroy(state.runtime_key);
	assert(!pthread_key_delete(late_key));
#endif
	assert(!pthread_join(thread, NULL));
	assert(pthread_calls == 2);
	assert(pthread_getspecific(repeat_key) == &parent_calls);
	assert(parent_calls == 0);
	assert(!pthread_key_delete(repeat_key));

	int pthread_local = 0;
	assert(!pthread_create(&thread, NULL, set_local_key, &pthread_local));
	assert(!pthread_join(thread, NULL));
	assert(pthread_local == 42);
	assert(!pthread_key_delete(local_key));

#ifdef __motor__
	int pthread_plain = 0;
	assert(!pthread_create(&thread, NULL, set_scheduling_key, &pthread_plain));
	assert(!pthread_join(thread, NULL));
	assert(pthread_plain == 1);
	assert(!pthread_key_delete(scheduling_key));
	assert(!pthread_key_delete(plain_key));
#endif

	return 0;
}

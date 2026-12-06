#include <stdio.h>
#include <pthread.h>
#include <assert.h>
 
_Thread_local unsigned int counter = 9999; 
_Thread_local unsigned int uninitialized;

#ifdef __motor__
#include <moto_rt.h>

// What clang registers the destructor of a C++ thread_local object with.
int __cxa_thread_atexit(void (*dtor)(void *), void *obj, void *dso_symbol);

static unsigned int counter_at_exit;

static void counter_dtor(void *obj)
{
	// The storage outlives the destructor: this is the thread's own counter,
	// as the thread left it.
	assert(obj == &counter);
	counter_at_exit = counter;
}

// Thread-local storage has the lifetime of its thread: a runtime destructor
// that takes three calls, its value put back or changed in between, still
// finds the thread's own counter on the last one.
static size_t same_key, changing_key;
static unsigned int same_calls, counter_at_same_end, counter_at_changing_end;

static void same_dtor(void *arg)
{
	unsigned int *calls = arg;
	if (++*calls < 3)
		moto_rt_tls_set(same_key, arg);
	else
		counter_at_same_end = counter;
}

static void changing_dtor(void *arg)
{
	uintptr_t call = (uintptr_t)arg;
	if (call < 3)
		moto_rt_tls_set(changing_key, (void *)(call + 1));
	else
		counter_at_changing_end = counter;
}

static void check_at_exit(void)
{
	assert(counter_at_exit == 10000);
	assert(same_calls == 3);
	assert(counter_at_same_end == 10000);
	assert(counter_at_changing_end == 10000);
	counter_at_exit = same_calls = counter_at_same_end = counter_at_changing_end = 0;
}

void *check_counter(void *arg);

// Rust std creates its threads through this same Motor runtime entry point.
static void foreign_check_counter(uint64_t arg)
{
	(void)arg;
	check_counter(NULL);
}
#endif
 
void *check_counter(void *arg)
{
	(void)arg;
#ifdef __motor__
	assert(!__cxa_thread_atexit(counter_dtor, &counter, NULL));
	moto_rt_tls_set(same_key, &same_calls);
	moto_rt_tls_set(changing_key, (void *)1);
#endif
	fprintf(stderr, "counter for worker thread: %d, at %p\n", counter, &counter);
	fflush(stderr);
	assert(counter == 9999);

	fprintf(stderr, "uninitialized data for worker thread: %d, at %p\n", uninitialized, &uninitialized);
	fflush(stderr);
	assert(uninitialized == 0);

	++counter;
	++uninitialized;
	fprintf(stderr, "counter for worker thread: %d\n", counter);
	fflush(stderr);
	assert(counter == 10000);
	assert(uninitialized == 1);
	return NULL;
}
 
int main()
{
	fprintf(stderr, "counter for main thread: %d, at %p\n", counter, &counter);
	fflush(stderr);
	assert(counter == 9999);

	fprintf(stderr, "uninitialized data for main thread: %d, at %p\n", uninitialized, &uninitialized);
	fflush(stderr);
	assert(uninitialized == 0);

	++counter;
	++uninitialized;
	fprintf(stderr, "counter for main: %d\n", counter);
	fflush(stderr);
	assert(counter == 10000);
	assert(uninitialized == 1);

#ifdef __motor__
	same_key = moto_rt_tls_create(same_dtor);
	changing_key = moto_rt_tls_create(changing_dtor);
#endif
	pthread_t thd;
	pthread_create(&thd, NULL, check_counter, NULL);
	pthread_join(thd, NULL);
#ifdef __motor__
	check_at_exit();
	int64_t handle = moto_rt_thread_spawn(foreign_check_counter, 1 << 20, 0);
	assert(handle > 0);
	assert(!moto_rt_thread_join(handle));
	check_at_exit();
#endif

	fprintf(stderr, "counter for main: %d\n", counter);
	fflush(stderr);
	assert(counter == 10000);
	assert(uninitialized == 1);

	return 0;
}

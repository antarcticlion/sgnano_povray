// sgnano の SGX（M33BEATOS のタスク + ABI 5.19 Core 0 サブタスク）の上の Boost.Thread 互換層（2026-11-06、2026-11-24 2コア対応）。
// POV-Ray 3.7 が使う分だけ:
// thread（作る・join・detach・yield・sleep）・mutex / recursive_mutex（scoped_lock）・condition・thread_specific_ptr・xtime。
// - 【2026-11-24】2 コア対応（SGX ABI 5.19）:
//   * RP2350 の排他命令（LDAEXB/STREXB）は PSRAM では効かないが SRAM なら Core 0 / Core 1 間でハードウェア排他が効く。
//   * sgx_libc.c が起動時に確保する sgx_sram_locks[1]（SRAM）を全体の守り（gguard）に使い、mutex / recursive_mutex / condition /
//     thread_specific_ptr をすべて Core 0 と Core 1 の両方から安全に使えるようにした。
//   * TraceTask（attributes.prefer_core0 == true）の 2 本目を Core 0 サブタスク（sgx->task_create_core0）で起動し、
//     Core 1 と Core 0 の両 DCP（倍精度コプロセッサ）を並列稼働させる。
// - 止める頼み（ESC）は API の待ちの中で効く（タスクはそこで終わる）
#ifndef POVRAY_SGX_COMPAT_BOOST_THREAD_HPP
#define POVRAY_SGX_COMPAT_BOOST_THREAD_HPP

#include <cstring>
#include <exception>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <cstdio>
#include <new>
#include <boost/function.hpp>
#include "sgx_api.h"

extern "C" const sgx_api_t *sgx;
extern "C" volatile uint8_t *sgx_sram_locks;   // sgx_libc.c: SRAM 上のスピンロック配列（[1] を glock に使用）
// 同期の部品の数（切り分け用。povray_sgx.cpp が置く）: [0] sram-lock mutex [1] fallback [2] sem を取れた [3] 取れずに見張り
extern "C" unsigned sgx_compat_counts[4];

namespace boost
{

struct xtime
{
    typedef long xtime_sec_t;
    typedef long xtime_nsec_t;
    xtime_sec_t sec;
    xtime_nsec_t nsec;
};

enum { TIME_UTC_ = 1 };

inline int xtime_get(xtime *t, int)
{
    const uint64_t us = sgx->us();
    t->sec = (long)(us / 1000000u);
    t->nsec = (long)((us % 1000000u) * 1000u);
    return 1;
}

namespace sgx_detail
{
    inline bool on_core0()
    {
        return sgx->size >= offsetof(sgx_api_t, core_id) + sizeof sgx->core_id
            && sgx->core_id && sgx->core_id() == 0u;
    }
    inline bool has_core0_abi()
    {
        return sgx->size >= offsetof(sgx_api_t, task_create_core0) + sizeof sgx->task_create_core0
            && sgx->task_create_core0 != nullptr;
    }
    // t までの µs（過ぎていれば 0、大きすぎれば SGX の待ちの上限の手前）
    inline uint32_t us_until(const xtime &t)
    {
        xtime now; xtime_get(&now, TIME_UTC_);
        const int64_t us = ((int64_t)t.sec - now.sec) * 1000000 + ((int64_t)t.nsec - now.nsec) / 1000;
        return us <= 0 ? 0u : (us >= 0xFFFFFFF0LL ? 0xFFFFFFF0u : (uint32_t)us);
    }
    // 譲る: API の yield は 1ms 眠る。POV-Ray の受け手の輪は 1 周ごとに yield するので、1 秒に 1000 通しかさばけず、
    // 描いたブロックの知らせが溜まってメモリが尽きた（2026-11-07）。20µs だけ眠る
    inline void short_yield() { sgx->sleep_us(20); }
    inline void log(const char *s) { sgx->log(s, (unsigned)std::strlen(s)); }

    // 全体で 1 つの守り（Core 0 / Core 1 両対応）。SRAM 上のスピンロック（sgx_sram_locks[1]）を使い、
    // 64 回スピンしても取れなければ 50µs 譲って Core 1 内の優先度逆転を防ぐ。
    // SRAM ロックが無い古い環境だけは従来の sgx->mutex_new() へフォールバック。
    inline sgx_mutex_t *glock_fb() { static sgx_mutex_t *g = nullptr; if (!g) g = sgx->mutex_new(); return g; }
    struct gguard {
        volatile uint8_t *lk;
        gguard() : lk(sgx_sram_locks ? &sgx_sram_locks[1] : nullptr)
        {
            if (lk) {
                unsigned spins = 0;
                while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
                    if (++spins >= 64u) { spins = 0; sgx->sleep_us(50u); }
                }
            } else {
                (void)sgx->mutex_lock(glock_fb(), SGX_WAIT_FOREVER);
            }
        }
        ~gguard()
        {
            if (lk) __atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
            else sgx->mutex_unlock(glock_fb());
        }
    };

    // 入れ子にできるロック（Core 0 / Core 1 共有）。無競合時は SRAM スピンロック経由で即獲得（RTOS 呼び出し不要）。
    class lock_core
    {
    public:
        lock_core() : owner(nullptr), depth(0) { sgx_compat_counts[sgx_sram_locks ? 0 : 1]++; }
        ~lock_core() {}
        void lock()
        {
            sgx_task_t *me = sgx->task_self();
            unsigned spins = 0;
            for (;;) {
                {
                    gguard g;
                    if (owner == me) { depth++; return; }
                    if (!owner) { owner = me; depth = 1; return; }
                }
                if (++spins >= 16u) { spins = 0; sgx->sleep_us(50u); }
            }
        }
        bool try_lock()
        {
            sgx_task_t *me = sgx->task_self();
            gguard g;
            if (owner == me) { depth++; return true; }
            if (owner) return false;
            owner = me; depth = 1;
            return true;
        }
        void unlock()
        {
            gguard g;
            if (depth && --depth == 0) owner = nullptr;
        }
    private:
        lock_core(const lock_core &);
        lock_core &operator=(const lock_core &);
        sgx_task_t *volatile owner;
        unsigned depth;
    };

    // Core 0 に乗っているレンダースレッドを追跡（同時 1 本を Core 0 へ配置）
    inline sgx_task_t *&core0_slot() { static sgx_task_t *p = nullptr; return p; }
    inline unsigned &render_spawn_seq() { static unsigned n = 0; return n; }
}

struct defer_lock_t {};
struct try_to_lock_t {};
struct adopt_lock_t {};

template<class M>
class unique_lock
{
public:
    explicit unique_lock(M &m_) : m(&m_), owns(false) { lock(); }
    unique_lock(M &m_, defer_lock_t) : m(&m_), owns(false) {}
    unique_lock(M &m_, try_to_lock_t) : m(&m_), owns(m_.try_lock()) {}
    unique_lock(M &m_, adopt_lock_t) : m(&m_), owns(true) {}
    ~unique_lock() { if (owns) m->unlock(); }
    void lock() { m->lock(); owns = true; }
    bool try_lock() { owns = m->try_lock(); return owns; }
    void unlock() { m->unlock(); owns = false; }
    bool owns_lock() const { return owns; }
    M *mutex() const { return m; }
private:
    unique_lock(const unique_lock &);
    unique_lock &operator=(const unique_lock &);
    M *m;
    bool owns;
};

class mutex
{
public:
    typedef unique_lock<mutex> scoped_lock;
    void lock() { c.lock(); }
    void unlock() { c.unlock(); }
    bool try_lock() { return c.try_lock(); }
private:
    sgx_detail::lock_core c;
};

class recursive_mutex
{
public:
    typedef unique_lock<recursive_mutex> scoped_lock;
    void lock() { c.lock(); }
    void unlock() { c.unlock(); }
    bool try_lock() { return c.try_lock(); }
private:
    sgx_detail::lock_core c;
};

// 待っている数を Core 1（セマフォ）と Core 0（世代見張り）に分けて管理。
// Core 0 からの notify_one / notify_all でも sgx->sem_give（c0task_sem_give）で Core 1 を即起床できる。
class condition
{
public:
    condition() : s(nullptr), waiters_c1(0), waiters_c0(0), gen(0)
    {
        if (!sgx_detail::on_core0()) s = sgx->sem_new(0, 0);
        sgx_compat_counts[s ? 2 : 3]++;
    }
    ~condition() { if (s && !sgx_detail::on_core0()) sgx->sem_free(s); }
    void notify_one()
    {
        bool give = false;
        {
            sgx_detail::gguard g;
            if (waiters_c1 > 0 || waiters_c0 > 0) {
                gen++;
                if (s && waiters_c1 > 0) { waiters_c1--; give = true; }
            }
        }
        if (give) sgx->sem_give(s);
    }
    void notify_all()
    {
        int n = 0;
        {
            sgx_detail::gguard g;
            gen++;
            if (s && waiters_c1 > 0) { n = waiters_c1; waiters_c1 = 0; }
        }
        while (n-- > 0) sgx->sem_give(s);
    }
    template<class L> void wait(L &l) { (void)timed_wait_us(l, SGX_WAIT_FOREVER); }
    template<class L> bool timed_wait(L &l, const xtime &t) { return timed_wait_us(l, sgx_detail::us_until(t)); }
    template<class L, class D> bool timed_wait(L &l, const D &d) { return timed_wait_us(l, (uint32_t)d.total_microseconds()); }
private:
    template<class L> bool timed_wait_us(L &l, uint32_t us)
    {
        const bool use_sem = (s != nullptr) && !sgx_detail::on_core0();
        unsigned g0;
        {
            sgx_detail::gguard g;
            g0 = gen;
            if (use_sem) waiters_c1++; else waiters_c0++;
        }
        l.unlock();
        bool got;
        if (use_sem) {
            got = sgx->sem_take(s, us) == 0;
        } else {
            const uint64_t t0 = sgx->us();
            for (;;) {
                { sgx_detail::gguard g; got = (gen != g0); }
                if (got || (us != SGX_WAIT_FOREVER && sgx->us() - t0 >= us)) break;
                sgx->sleep_us(100u);
            }
        }
        if (use_sem) {
            if (!got) { sgx_detail::gguard g; if (waiters_c1 > 0) waiters_c1--; }
        } else {
            sgx_detail::gguard g;
            if (waiters_c0 > 0) waiters_c0--;
        }
        l.lock();
        return got;
    }
    condition(const condition &);
    condition &operator=(const condition &);
    sgx_sem_t *s;
    volatile int waiters_c1;
    volatile int waiters_c0;
    volatile unsigned gen;
};
typedef condition condition_variable;
typedef condition condition_variable_any;

class thread
{
public:
    struct attributes
    {
        attributes() : stack(0), prefer_core0(false) {}
        void set_stack_size(std::size_t n) { stack = n; }
        void set_prefer_core0(bool v) { prefer_core0 = v; }
        std::size_t stack;
        bool prefer_core0;
    };
    class id
    {
    public:
        id() : t(nullptr) {}
        explicit id(sgx_task_t *t_) : t(t_) {}
        bool operator==(const id &o) const { return t == o.t; }
        bool operator!=(const id &o) const { return t != o.t; }
        bool operator<(const id &o) const { return t < o.t; }
    private:
        sgx_task_t *t;
    };

    thread() : t(nullptr) {}
    // 優先度（2026-11-07）: POV-Ray のバックエンドのスレッド（描く・解析・取り仕切り）は Task::NewBoostThread が attributes で作る。
    // これを 1 段低くし（SGX の 9 + 1）、フロントエンドの受け手（vfe の worker、attributes なし）が知らせを受けたらすぐ割り込んで片づけるようにする。
    template<class F> explicit thread(F f) : t(nullptr) { start(boost::function0<void>(f), 0, 0, false); }
    template<class F> thread(attributes a, F f) : t(nullptr) { start(boost::function0<void>(f), a.stack, 1, a.prefer_core0); }
    template<class F> thread(F f, int stack) : t(nullptr) { start(boost::function0<void>(f), (std::size_t)stack, 1, false); }
    ~thread() {}

    void join()
    {
        if (t) {
            sgx_task_t *joined = t;
            t = nullptr;
            (void)sgx->task_join(joined, SGX_WAIT_FOREVER);
            sgx_detail::gguard g;
            if (sgx_detail::core0_slot() == joined) sgx_detail::core0_slot() = nullptr;
        }
    }
    bool timed_join(const xtime &) { join(); return true; }
    void detach() { t = nullptr; }
    bool joinable() const { return t != nullptr; }
    id get_id() const { return id(t); }
    void interrupt() {}

    static void yield() { sgx_detail::short_yield(); }
    static unsigned hardware_concurrency() { return sgx_detail::has_core0_abi() ? 2u : 1u; }
    static void sleep(const xtime &x) { const uint32_t us = sgx_detail::us_until(x); if (us) sgx->sleep_us(us); }
private:
    struct start_arg { boost::function0<void> fn; };
    static void log_uncaught(const char *what)
    {
        char b[160];
        snprintf(b, sizeof b, "[pov] thread %p ended by an uncaught exception: %s\n", (void *)sgx->task_self(), what ? what : "?");
        sgx_detail::log(b);
    }
    static uint32_t stack_for(std::size_t asked, unsigned prio)
    {
        enum : uint32_t { MIN = 64u * 1024u, BACKEND_MIN = 128u * 1024u, MAX = 256u * 1024u };
        uint32_t st = asked ? (uint32_t)asked : MIN;
        if (prio && st < BACKEND_MIN) st = BACKEND_MIN;
        if (st < MIN) st = MIN;
        if (st > MAX) st = MAX;
        return st;
    }
    static void entry(void *p)
    {
        start_arg *a = static_cast<start_arg *>(p);
        try { a->fn(); }
        catch (const std::exception &e) { log_uncaught(e.what()); }
        catch (...) { log_uncaught("(not a std::exception)"); }
        delete a;
    }
    void start(const boost::function0<void> &f, std::size_t stack, unsigned prio, bool prefer_core0)
    {
        start_arg *a = new start_arg;
        a->fn = f;
        const uint32_t st = stack_for(stack, prio);
        bool on_c0 = false;
        if (prefer_core0 && sgx_detail::has_core0_abi() && !sgx_detail::on_core0()) {
            bool pick_c0 = false;
            {
                sgx_detail::gguard g;
                const unsigned seq = sgx_detail::render_spawn_seq()++;
                sgx_task_t *&c0 = sgx_detail::core0_slot();
                if (c0 && !sgx->task_alive(c0)) c0 = nullptr;
                // 1 本目（seq 偶数）は Core 1、2 本目（seq 奇数）で Core 0 が空いていれば Core 0 へ配置
                if ((seq & 1u) == 1u && !c0) pick_c0 = true;
            }
            if (pick_c0) {
                t = sgx->task_create_core0(entry, a, st, false, "povc0");
                if (t) {
                    on_c0 = true;
                    sgx_detail::gguard g;
                    sgx_detail::core0_slot() = t;
                }
            }
        }
        if (!t) t = sgx->task_create(entry, a, st, prio, false, prio ? "povb" : "pov");
        char b[128];
        sgx_mem_info_t mi; std::memset(&mi, 0, sizeof mi); if (sgx->mem_info) sgx->mem_info(&mi);
        snprintf(b, sizeof b, "[pov] thread %p (core %u, prio +%u, stack %lu, PSRAM free %lu largest %lu)\n",
                 (void *)t, on_c0 ? 0u : 1u, prio, (unsigned long)st,
                 (unsigned long)mi.psram_free, (unsigned long)mi.psram_largest);
        sgx_detail::log(b);
        if (!t) { delete a; throw std::bad_alloc(); }
    }
    thread(const thread &);
    thread &operator=(const thread &);
    sgx_task_t *t;
};

namespace this_thread
{
    inline void yield() { sgx_detail::short_yield(); }
    inline thread::id get_id() { return thread::id(sgx->task_self()); }
    inline void sleep(const xtime &x) { thread::sleep(x); }
}

// タスクごとの値（24 タスクまで。SGX の 1 回の実行のタスクの上限と同じ）
template<class T>
class thread_specific_ptr
{
public:
    thread_specific_ptr() : cleanup(nullptr) { clear(); }
    explicit thread_specific_ptr(void (*c)(T *)) : cleanup(c) { clear(); }
    ~thread_specific_ptr() {}
    T *get() const
    {
        sgx_task_t *me = sgx->task_self();   // 読むだけは守らない（よく呼ばれる。set は値を書いてから持ち主を書く）
        for (unsigned i = 0; i < N; i++) if (slot[i].t == me) return slot[i].p;
        return nullptr;
    }
    T *operator->() const { return get(); }
    T &operator*() const { return *get(); }
    T *release() { T *q = get(); set(nullptr); return q; }
    void reset(T *q = nullptr)
    {
        T *old = get();
        if (old && old != q) { if (cleanup) cleanup(old); else delete old; }
        set(q);
    }
private:
    enum { N = 24 };
    struct ent { sgx_task_t *volatile t; T *volatile p; };
    void clear() { for (unsigned i = 0; i < N; i++) { slot[i].t = nullptr; slot[i].p = nullptr; } }
    void set(T *q)
    {
        sgx_task_t *me = sgx->task_self();
        sgx_detail::gguard g;
        for (unsigned i = 0; i < N; i++) if (slot[i].t == me) { slot[i].p = q; __asm volatile ("dmb" ::: "memory"); if (!q) slot[i].t = nullptr; return; }
        if (!q) return;
        for (unsigned i = 0; i < N; i++) if (!slot[i].t || !sgx->task_alive(slot[i].t)) { slot[i].p = q; __asm volatile ("dmb" ::: "memory"); slot[i].t = me; return; }
    }
    void (*cleanup)(T *);
    ent slot[N];
};

} // namespace boost

#endif

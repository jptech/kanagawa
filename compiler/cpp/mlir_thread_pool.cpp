// See mlir_thread_pool.h. Compiled without RTTI, as LLVM is: a class derived from one of LLVM's needs its typeinfo
// otherwise, which LLVM's archives do not have.

#include "mlir_thread_pool.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/thread.h>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#endif

namespace
{
// Address space: only what a thread uses is ever committed
constexpr unsigned g_stackSize = 64 * 1024 * 1024;

#ifdef _WIN32
// llvm::thread would commit the whole stack: half a gigabyte for eight threads
class Thread
{
  public:
    explicit Thread(std::function<void()> function) : _function(std::make_unique<std::function<void()>>(std::move(function)))
    {
        _handle = reinterpret_cast<HANDLE>(
            _beginthreadex(nullptr, g_stackSize, Main, _function.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));

        if (!_handle)
        {
            llvm::report_fatal_error("cannot start a thread");
        }
    }

    void Join()
    {
        WaitForSingleObject(_handle, INFINITE);
        CloseHandle(_handle);
    }

  private:
    static unsigned __stdcall Main(void* const function)
    {
        (*static_cast<std::function<void()>*>(function))();

        return 0;
    }

    std::unique_ptr<std::function<void()>> _function;
    HANDLE _handle;
};
#else
class Thread
{
  public:
    explicit Thread(std::function<void()> function) : _thread(std::optional<unsigned>(g_stackSize), std::move(function)) {}

    void Join() { _thread.join(); }

  private:
    llvm::thread _thread;
};
#endif

thread_local bool t_isWorker = false;

class MlirThreadPool final : public llvm::ThreadPoolInterface
{
  public:
    explicit MlirThreadPool(const unsigned maxThreads) : _maxThreads(maxThreads) {}

    ~MlirThreadPool() override
    {
        wait();

        {
            std::unique_lock<std::mutex> lock(_mutex);

            _exit = true;
        }

        _changed.notify_all();

        for (Thread& thread : _threads)
        {
            thread.Join();
        }
    }

    void wait() override
    {
        std::unique_lock<std::mutex> lock(_mutex);

        _changed.wait(lock, [&]() { return _unfinished.empty(); });
    }

    // A worker runs the group's tasks while it waits for them, or all workers could end up waiting. It takes no others:
    // they could be long, and would run on top of what this thread is in the middle of.
    void wait(llvm::ThreadPoolTaskGroup& group) override
    {
        std::unique_lock<std::mutex> lock(_mutex);

        while (_unfinished.count(&group))
        {
            const auto task = t_isWorker ? std::find_if(_tasks.begin(), _tasks.end(),
                                                        [&](const Task& t) { return t._group == &group; })
                                         : _tasks.end();

            if (task != _tasks.end())
            {
                Run(task, lock);
            }
            else
            {
                _changed.wait(lock);
            }
        }
    }

    unsigned getMaxConcurrency() const override { return _maxThreads; }

  private:
    struct Task
    {
        llvm::unique_function<void()> _function;
        llvm::ThreadPoolTaskGroup* _group;
    };

    void asyncEnqueue(llvm::unique_function<void()> function, llvm::ThreadPoolTaskGroup* const group) override
    {
        {
            std::unique_lock<std::mutex> lock(_mutex);

            _tasks.push_back({std::move(function), group});
            _unfinished[group]++;

            if ((_tasks.size() > _idleThreads) && (_threads.size() < _maxThreads))
            {
                _threads.emplace_back([this]() { WorkerMain(); });
            }
        }

        _changed.notify_all();
    }

    void WorkerMain()
    {
        t_isWorker = true;

        std::unique_lock<std::mutex> lock(_mutex);

        while (true)
        {
            if (!_tasks.empty())
            {
                Run(_tasks.begin(), lock);
            }
            else if (_exit)
            {
                return;
            }
            else
            {
                _idleThreads++;
                _changed.wait(lock);
                _idleThreads--;
            }
        }
    }

    // Called with the lock held, which is released while the task runs
    void Run(const std::deque<Task>::iterator it, std::unique_lock<std::mutex>& lock)
    {
        Task task = std::move(*it);
        _tasks.erase(it);

        lock.unlock();
        task._function();
        task._function = nullptr;
        lock.lock();

        const auto unfinished = _unfinished.find(task._group);

        if (--unfinished->second == 0)
        {
            _unfinished.erase(unfinished);
            _changed.notify_all();
        }
    }

    const unsigned _maxThreads;

    std::mutex _mutex;

    // Notified when there is a new task, when the last task of a group is done, and at the end
    std::condition_variable _changed;

    std::deque<Task> _tasks;

    // The number of tasks of each group that are waiting or running; groups without any are absent
    llvm::DenseMap<llvm::ThreadPoolTaskGroup*, unsigned> _unfinished;

    std::vector<Thread> _threads;
    size_t _idleThreads = 0;
    bool _exit = false;
};
} // namespace

std::unique_ptr<llvm::ThreadPoolInterface> CreateMlirThreadPool(const unsigned maxThreads)
{
    return std::make_unique<MlirThreadPool>(maxThreads);
}

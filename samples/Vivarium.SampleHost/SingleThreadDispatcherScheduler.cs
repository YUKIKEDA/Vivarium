using System.Collections.Concurrent;

namespace Vivarium.SampleHost;

/// <summary>
/// Dedicated single-thread <see cref="TaskScheduler"/> simulating a desktop GUI main/UI thread.
/// </summary>
public sealed class SingleThreadDispatcherScheduler : TaskScheduler, IDisposable
{
    private readonly BlockingCollection<Task> _queue = new();
    private readonly Thread _thread;

    /// <summary>
    /// Initializes and starts the dedicated dispatcher thread.
    /// </summary>
    public SingleThreadDispatcherScheduler(string threadName = "VivariumMainDispatcher")
    {
        _thread = new Thread(PumpLoop)
        {
            Name = threadName,
            IsBackground = true,
        };
        _thread.Start();
    }

    /// <summary>Gets the managed thread ID of the dedicated UI/dispatcher thread.</summary>
    public int ThreadId => _thread.ManagedThreadId;

    /// <inheritdoc />
    public override int MaximumConcurrencyLevel => 1;

    /// <inheritdoc />
    public void Dispose()
    {
        _queue.CompleteAdding();
        if (Environment.CurrentManagedThreadId != _thread.ManagedThreadId)
        {
            _thread.Join(TimeSpan.FromSeconds(3));
        }

        _queue.Dispose();
    }

    /// <inheritdoc />
    protected override IEnumerable<Task> GetScheduledTasks() => _queue.ToArray();

    /// <inheritdoc />
    protected override void QueueTask(Task task)
    {
        try
        {
            _queue.Add(task);
        }
        catch (InvalidOperationException)
        {
        }
    }

    /// <inheritdoc />
    protected override bool TryExecuteTaskInline(Task task, bool taskWasPreviouslyQueued) =>
        Environment.CurrentManagedThreadId == _thread.ManagedThreadId &&
        !taskWasPreviouslyQueued &&
        TryExecuteTask(task);

    private void PumpLoop()
    {
        var syncCtx = new SchedulerSynchronizationContext(this);
        SynchronizationContext.SetSynchronizationContext(syncCtx);

        foreach (Task task in _queue.GetConsumingEnumerable())
        {
            TryExecuteTask(task);
        }
    }

    private sealed class SchedulerSynchronizationContext(SingleThreadDispatcherScheduler scheduler)
        : SynchronizationContext
    {
        public override void Post(SendOrPostCallback d, object? state)
        {
            _ = Task.Factory.StartNew(
                () => d(state),
                CancellationToken.None,
                TaskCreationOptions.None,
                scheduler);
        }
    }
}

using System;
using System.Threading;
using System.Threading.Tasks;

/// <summary>
/// Runs an indexed operation with the same sequential behavior used by the
/// translator's parallel stages. Keeping the sequential path explicit makes
/// single-threaded runs deterministic and avoids AggregateException wrapping.
/// </summary>
internal static class IndexedParallel
{
    internal static void For(int count, ParallelOptions parallelOptions, Action<int> body)
    {
        if (count <= 0)
        {
            return;
        }

        if (parallelOptions.MaxDegreeOfParallelism <= 1 || count == 1)
        {
            for (var index = 0; index < count; index++)
            {
                body(index);
            }

            return;
        }

        try
        {
            Parallel.For(0, count, parallelOptions, body);
        }
        catch (AggregateException ex)
        {
            // Preserve the recursive translator's historical behavior: a
            // single worker failure is reported as that failure, while a
            // genuinely multi-failure pass remains aggregate-shaped.
            throw ex.InnerExceptions.Count == 1 ? ex.InnerExceptions[0] : ex;
        }
    }

    /// <summary>
    /// Produces every index on the workers, handed out in ascending order, and consumes the results in that
    /// same order on a thread of its own. At most <paramref name="resultsPerWorker"/> results per worker
    /// wait for the consumer, however slow one index is. The first failure on either side stops the
    /// hand-out and is thrown once nothing runs anymore.
    /// </summary>
    internal static void ForOrdered<T>(
        int count, ParallelOptions parallelOptions, int resultsPerWorker, Func<int, T> produce, Action<int, T> consume)
    {
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(resultsPerWorker);
        var workers = Math.Min(parallelOptions.MaxDegreeOfParallelism, count);
        if (workers <= 1)
        {
            For(count, parallelOptions, index => consume(index, produce(index)));
            return;
        }

        // a ring of the indexes that are handed out but not consumed yet. everything below is guarded by gate.
        var window = (int)Math.Min((long)workers * resultsPerWorker, count);
        var gate = new object();
        var results = new T[window];
        var ready = new bool[window];
        var next = 0;
        var consumed = 0;
        var stopped = false;

        // blocked most of the time, which the thread pool handles badly while the workers fill it
        var consumer = Task.Factory.StartNew(
            Consume, CancellationToken.None, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        try
        {
            For(workers, parallelOptions, _ => Produce());
        }
        catch
        {
            // the worker's failure is the one to report, but the consumer can't outlive this call
            Stop();
            Task.WaitAny(consumer);
            throw;
        }
        consumer.GetAwaiter().GetResult();

        void Produce()
        {
            try
            {
                while (TakeIndex() is { } index)
                {
                    parallelOptions.CancellationToken.ThrowIfCancellationRequested();
                    var result = produce(index);
                    lock (gate)
                    {
                        results[index % window] = result;
                        ready[index % window] = true;
                        if (index == consumed) Monitor.PulseAll(gate);
                    }
                }
            }
            catch
            {
                Stop();
                throw;
            }
        }

        // the lowest index that isn't consumed is always handed out already, so a full window empties
        int? TakeIndex()
        {
            lock (gate)
            {
                while (!stopped && next < count && next - consumed >= window) Monitor.Wait(gate);
                return stopped || next >= count ? null : next++;
            }
        }

        void Consume()
        {
            try
            {
                for (var index = 0; index < count; index++)
                {
                    T result;
                    lock (gate)
                    {
                        while (!stopped && !ready[index % window]) Monitor.Wait(gate);
                        if (stopped) return;
                        result = results[index % window];
                        results[index % window] = default!;
                        ready[index % window] = false;
                    }
                    consume(index, result);
                    lock (gate)
                    {
                        consumed = index + 1;
                        Monitor.PulseAll(gate);
                    }
                }
            }
            catch
            {
                Stop();
                throw;
            }
        }

        void Stop()
        {
            lock (gate)
            {
                stopped = true;
                Monitor.PulseAll(gate);
            }
        }
    }
}

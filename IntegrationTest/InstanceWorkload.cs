using System.Diagnostics;
using System.Runtime.CompilerServices;

namespace Example;

// Two workloads that differ only in the name of a frame. Instances with
// identical labels run one each, so a merged profile shows the CPU time of each instance.
public static class InstanceWorkload
{
    private static long _sink;

    [MethodImpl(MethodImplOptions.NoInlining)]
    public static long WorkA() => Burn() + 1;

    [MethodImpl(MethodImplOptions.NoInlining)]
    public static long WorkB() => Burn() + 2;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static long Burn()
    {
        long deadline = Stopwatch.GetTimestamp() + Stopwatch.Frequency / 10;
        long value = Volatile.Read(ref _sink);
        do
        {
            for (int i = 0; i < 100_000; i++) value = unchecked(value * 1664525 + 1013904223);
        } while (Stopwatch.GetTimestamp() < deadline);
        Volatile.Write(ref _sink, value);
        return value;
    }
}

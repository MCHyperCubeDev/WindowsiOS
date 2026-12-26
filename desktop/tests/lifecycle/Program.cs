using System.Diagnostics;
using WindowsiOS_Desktop.Services;

Process Launch(params string[] arguments)
{
    var start = new ProcessStartInfo(Environment.ProcessPath!)
    {
        UseShellExecute = false,
        CreateNoWindow = true,
    };
    foreach (string argument in arguments) start.ArgumentList.Add(argument);
    return Process.Start(start) ?? throw new Exception("Cannot start lifecycle helper.");
}

if (args[0] == "--child")
{
    File.WriteAllText(args[1], Environment.ProcessId.ToString());
    await Task.Delay(Timeout.Infinite);
    return;
}
if (args[0] == "--owner")
{
    using var job = new ProcessJob();
    using var child = Launch("--child", args[1] + ".child");
    job.Attach(child);
    File.WriteAllText(args[1], child.Id.ToString());
    await Task.Delay(Timeout.Infinite);
    return;
}

string directory = Path.Combine(Path.GetFullPath(args[0]), "lifecycle-" + Guid.NewGuid().ToString("N"));
Directory.CreateDirectory(directory);
async Task WaitForFile(string path)
{
    var clock = Stopwatch.StartNew();
    while (!File.Exists(path))
    {
        if (clock.Elapsed.TotalSeconds > 10) throw new Exception("Helper did not start.");
        await Task.Delay(20);
    }
}
async Task MustExit(Process child)
{
    await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(10));
    if (!child.HasExited) throw new Exception("Orphan helper survived.");
}

using (var job = new ProcessJob())
using (var child = Launch("--child", Path.Combine(directory, "normal")))
{
    try
    {
        job.Attach(child);
        await WaitForFile(Path.Combine(directory, "normal"));
        job.Dispose();
        await MustExit(child);
        Console.WriteLine("PASS: closing the job terminates its running child.");
    }
    finally { if (!child.HasExited) child.Kill(true); }
}

string ownerState = Path.Combine(directory, "owner");
using (var owner = Launch("--owner", ownerState))
{
    Process? child = null;
    try
    {
        await WaitForFile(ownerState);
        child = Process.GetProcessById(int.Parse(File.ReadAllText(ownerState)));
        await WaitForFile(ownerState + ".child");
        owner.Kill();
        await MustExit(owner);
        await MustExit(child);
        Console.WriteLine("PASS: abrupt owner termination also terminates its child.");
    }
    finally
    {
        if (!owner.HasExited) owner.Kill(true);
        if (child != null) { if (!child.HasExited) child.Kill(true); child.Dispose(); }
    }
}
Console.WriteLine("2 lifecycle checks, 0 failures. Artifacts: " + directory);

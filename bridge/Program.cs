// Hosts OpenHardwareMonitorLib and answers the C++ program over stdin/stdout.
//
// Protocol (UTF-8, one record per line, tab separated):
//   bridge -> "READY"                      once the hardware is enumerated
//   host   -> "r"                          request one sample
//   bridge -> "S\t<hwType>\t<hw>\t<sensorType>\t<sensor>\t<value>"   (many)
//   bridge -> "END"                        end of sample
//   host   -> "q"                          quit
//   bridge -> "ERR\t<message>"             fatal problem (then exits)

using System;
using System.Globalization;
using System.Text;
using OpenHardwareMonitor.Hardware;

static class Program
{
    static void Main()
    {
        Console.OutputEncoding = new UTF8Encoding(false);

        var computer = new Computer
        {
            IsCpuEnabled = true,
            IsGpuEnabled = true,
            IsMemoryEnabled = true,
            IsMotherboardEnabled = true,
            IsControllerEnabled = true,
            IsStorageEnabled = true,
            IsPsuEnabled = true,
            IsBatteryEnabled = true,
            IsNetworkEnabled = false,
        };

        try
        {
            computer.Open(false);
        }
        catch (Exception e)
        {
            Console.WriteLine("ERR\t" + Clean(e.Message));
            return;
        }

        Console.WriteLine("READY");
        Console.Out.Flush();

        string line;
        while ((line = Console.ReadLine()) != null)
        {
            if (line == "q") break;
            try
            {
                foreach (var hw in computer.Hardware) Dump(hw, null);
            }
            catch (Exception e)
            {
                Console.WriteLine("ERR\t" + Clean(e.Message));
            }
            Console.WriteLine("END");
            Console.Out.Flush();
        }

        computer.Close();
    }

    static void Dump(IHardware hw, string parentName)
    {
        hw.Update();
        string name = parentName == null ? hw.Name : parentName + " / " + hw.Name;
        foreach (var s in hw.Sensors)
        {
            float? v = s.Value;
            if (!v.HasValue || float.IsNaN(v.Value) || float.IsInfinity(v.Value)) continue;
            Console.WriteLine("S\t" + hw.HardwareType + "\t" + Clean(name) + "\t" + s.SensorType + "\t" +
                              Clean(s.Name) + "\t" + v.Value.ToString("R", CultureInfo.InvariantCulture));
        }
        foreach (var sub in hw.SubHardware) Dump(sub, name);
    }

    static string Clean(string s)
    {
        return (s ?? "").Replace('\t', ' ').Replace('\r', ' ').Replace('\n', ' ');
    }
}

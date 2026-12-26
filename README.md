# GPS Windows Time Provider

A little Windows internals experiment: using a GPS location sensor as a time source for the Windows Time Service.

## What is this?

I've always enjoyed poking around under the hood in Windows and seeing what can be made to work with some of its lesser-known APIs. This project came about from experimenting with the Windows Sensors API and wondering whether it would be possible to use a GPS location sensor as a time source for the Windows Time Service (W32Time).

It turns out it is!

I've written a native Windows Time Provider DLL that uses the Windows Sensors API to find an available GPS location sensor, retrieve its timestamps and feed them into the Windows Time Service.

The idea is to provide Windows with another potential source of time, alongside its normal NTP client.

It's a fairly specialised little project, but hopefully somebody else might find it interesting or useful.

## Features

- **Native Windows Time Provider:** Integrates directly with the Windows Time Service using the documented Time Provider API.
- **GPS sensor discovery:** Uses the Windows Sensors API to locate an available GPS location sensor.
- **On-demand operation:** The GPS sensor is activated when W32Time requests a time sample rather than being kept running continuously.
- **Timestamp validation:** Filters sensor reports to identify timestamps aligned to whole-second boundaries.
- **Warm-up filtering:** Requires three consecutive qualifying sensor reports before publishing a time sample.
- **Sensor quality checking:** Rejects explicitly invalid or unacceptable sensor error-radius readings.
- **Automatic cleanup:** Releases the GPS sensor after a sample has been delivered or the acquisition attempt has timed out.
- **NTP coexistence:** Can operate alongside the standard Windows NTP client.

## How it works

The DLL implements the Windows Time Provider API and communicates with W32Time through three exported functions:

- `TimeProvOpen`
- `TimeProvCommand`
- `TimeProvClose`

When Windows requests a time sample, the provider wakes a background worker thread and attempts to acquire a GPS location sensor through the Windows Sensors API.

Once the sensor is available, it requests a report interval of approximately one second and listens for sensor data updates.

The timestamp from each sensor report is then checked before being considered suitable for use.

### The interesting bit: GPS timestamps and 1PPS

This is probably the most interesting part of the whole project.

During experimentation, I noticed something rather unexpected about the timestamps being returned by the GPS location sensor.

Reports containing timestamps aligned precisely to whole-second boundaries appear to coincide with the GPS receiver's 1PPS (one pulse per second) signal.

This behaviour isn't documented as a guaranteed feature of the Windows Sensors API, but it was consistent enough in my testing to make me investigate it further.

I've used this observation as the basis for a simple timestamp filter.

The provider rejects reports where the fractional-second component of the timestamp is 1 millisecond or greater. In other words, it looks for timestamps that fall within the first millisecond of a whole second.

It also requires three consecutive qualifying reports before publishing a sample to W32Time.

I should stress that this is an experimentally observed behaviour, not a documented guarantee. It may depend on the GPS receiver, its driver and the particular Windows sensor implementation.

Also, the timestamp alignment shouldn't be confused with a direct measurement of the physical 1PPS edge or a guarantee of absolute timing accuracy.

### Time sample generation

Once three consecutive clean reports have been received, the provider calculates the difference between the GPS sensor timestamp and the current system time.

A fixed 10 ms compensation is then applied to the calculated offset.

The resulting sample is passed back to W32Time using its normal time provider callback mechanism.

The sample currently advertises a dispersion estimate of 20 ms. This is a configured estimate rather than a measured guarantee of GPS timing accuracy.

### Sensor handling

I didn't particularly want to leave the GPS sensor running continuously just to provide occasional time samples.

Instead, the provider uses an on-demand approach:

1. W32Time requests a sample.
2. The background worker attempts to acquire a GPS location sensor.
3. The provider waits for qualifying sensor reports.
4. Three consecutive clean reports are required.
5. A time sample is made available to W32Time.
6. Once W32Time retrieves the sample, the GPS sensor is released.

GPS acquisition has a timeout of 45 seconds. If a suitable sample isn't obtained, the acquisition attempt is abandoned and the sensor is released.

The sensor report interval is requested as 1,000 milliseconds, although this is only a preference and depends on the sensor implementation.

## Requirements

I've developed and tested this project using:

| Component | Configuration |
|---|---|
| IDE | Visual Studio 2022 |
| Platform | x64 |
| Windows SDK | 10.0 |
| C++ standard | C++17 |
| Project type | Native C++ DLL |

You'll also need:

- A Windows installation with the Windows Time Service.
- A GPS location sensor exposed through the Windows Sensors API.
- Appropriate permissions to access the sensor.
- Administrator privileges for installation and registry configuration.

I've only specifically targeted and tested x64. I suspect adapting the project for other architectures or toolchains would require relatively little effort, but I haven't tested that myself.

## Building

The project is intended to be built using Visual Studio 2022.

1. Open the solution file in Visual Studio.
2. Select the **Release** configuration.
3. Select **x64** as the target platform.
4. Check that the Windows SDK and C++17 language standard are selected.
5. Build the solution.

The output will be a native DLL.

The project links against the following Windows libraries:

- `sensorsapi.lib`
- `portabledeviceguids.lib`
- `propsys.lib`
- `ole32.lib`

The DLL exports its Windows Time Provider entry points through `Exports.def`.

## Installation

Installation requires registering the DLL with the Windows Time Service.

The provider registration is deliberately kept to the bare minimum required by the Windows Time Provider API.

The relevant registry location is:

`HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\WWAN_GPS_Sensor`

The following three registry values are required:

| Value | Type | Data | Purpose |
|---|---|---|---|
| `DllName` | REG_SZ | Full path to the DLL | Specifies the provider DLL |
| `Enabled` | REG_DWORD | `1` | Enables the provider |
| `InputProvider` | REG_DWORD | `1` | Identifies it as an input provider |

### Example registry configuration

The following is an example of the registration file. You'll need to change the DLL path to wherever you've installed it.

Save as `install.reg`:

```reg
Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\WWAN_GPS_Sensor]
"DllName"="C:\\Windows\\System32\\WWAN_GPS_Sensor.dll"
"Enabled"=dword:00000001
"InputProvider"=dword:00000001
```

Run the file and accept the registry changes. Administrator privileges are required.

**Important:** Make sure the DLL is installed in the location specified by `DllName`.

After registration, restart the Windows Time Service from an elevated command prompt:

```cmd
net stop w32time
net start w32time
```

The provider should now be available to W32Time.

## Configuring Windows Time Service

One thing worth understanding is that Windows doesn't provide a simple priority setting for input time providers.

You can't tell W32Time to always prefer one registered input provider over another using a provider priority value.

Instead, Windows manages the available time sources using its own time-source selection and synchronisation behaviour.

Personally, I think this is probably the most useful way to run the provider.

You can leave the standard Windows NTP client enabled alongside the GPS provider. This gives Windows the option of using whichever suitable time source is available.

For example:

- GPS is available: the GPS provider can supply time samples.
- GPS is unavailable: the normal NTP configuration remains available.

### Using GPS as the only time provider

If you'd prefer to use GPS exclusively, you can disable the standard Windows NTP client.

The relevant registry key is:

`HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\NtpClient`

Set its `Enabled` value to `0`:

```reg
Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\NtpClient]
"Enabled"=dword:00000000
```

Restart the Windows Time Service after making the change.

Be aware that disabling the NTP client removes that source as a fallback. If the GPS sensor becomes unavailable, Windows may be left without another suitable time source.

## Checking the configuration

A few useful commands for checking the Windows Time Service configuration:

Show the current configuration:

```cmd
w32tm /query /configuration
```

Show the current time-service status:

```cmd
w32tm /query /status
```

Show the configured peers:

```cmd
w32tm /query /peers
```

These commands are useful for checking the general W32Time configuration and synchronisation state.

For more detailed troubleshooting, I'd also recommend checking the Windows System event log for W32Time-related events.

## Troubleshooting

### The GPS sensor isn't detected

The provider relies entirely on the Windows Sensors API.

If Windows itself cannot see the GPS location sensor, the provider won't be able to use it either.

Check that:

- The GPS receiver is connected and functioning.
- Windows recognises it as a location sensor.
- The relevant sensor driver is installed.
- Applications are permitted to access the location sensor.

### Windows isn't loading the provider

Check the registry registration carefully.

In particular:

- `DllName` must point to the correct DLL.
- `Enabled` must be set to `1`.
- `InputProvider` must be set to `1`.
- The DLL must be accessible to the Windows Time Service.

Restart W32Time after changing the configuration.

### No time samples are being produced

The provider requires three consecutive qualifying sensor reports.

If the sensor doesn't provide timestamps aligned closely enough to whole-second boundaries, no sample will be published.

GPS acquisition also has a 45-second timeout, so an unavailable or slow-to-acquire sensor may result in an unsuccessful attempt.

### GPS works but Windows doesn't synchronise

Remember that registering an input provider doesn't guarantee that Windows will select it as its active time source.

W32Time still manages time-source selection and synchronisation according to its own configuration and rules.

Check that other configured time sources aren't interfering with the behaviour you're expecting.

## Uninstallation

To remove the provider:

1. Open an elevated command prompt.
2. Stop the Windows Time Service.
3. Remove the provider registry key.
4. Restart the Windows Time Service.
5. Remove the DLL.

Stop the service:

```cmd
net stop w32time
```

Remove the provider registration:

```cmd
reg delete "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\WWAN_GPS_Sensor" /f
```

Restart the service:

```cmd
net start w32time
```

You can then delete the DLL.

If you previously disabled the standard NTP client and want to restore it, set its `Enabled` value back to `1` and restart W32Time.

## Disclaimer

This is a personal project that I've put together out of curiosity and a general interest in tinkering with Windows internals.

Although I've tested it and it works in my setup, it's very much an experimental project. I make no guarantees about its accuracy, reliability or suitability for any particular purpose.

In particular, this shouldn't be considered a replacement for dedicated timing hardware or a professionally engineered precision time synchronisation solution.

Use it at your own risk. I'm not responsible for any clock-related mishaps, missed appointments or other consequences of using it!

## Licence (or lack of one!)

I'm not particularly interested in getting involved with formal open-source licensing for this little project.

If you find the code useful, feel free to get in touch. I'd be genuinely interested to hear what you've done with it, whether you've modified it, improved it or used it in something interesting.

I'd also appreciate a quick email if you end up using any of the code. It's always nice to know that something you've tinkered with has been useful to somebody else!

I'm not looking to make money from this or impose any particular restrictions on how people experiment with it.

Just please drop me an email if you find it useful. I'd love to hear about it!

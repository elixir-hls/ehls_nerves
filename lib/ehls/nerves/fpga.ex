defmodule EHLS.Nerves.FPGA do
  @moduledoc """
  The FPGA of the board, as a process of the application's supervision tree: it loads the circuits when it starts and
  takes them out when it stops. The processes that use the circuits come after it, under `:rest_for_one`:

      children = [{EHLS.Nerves.FPGA, otp_app: :my_app}, MyApp.Radio]
      Supervisor.start_link(children, strategy: :rest_for_one)

  Options:

    * `otp_app:` the application whose `priv/ehls` holds the build's files: `ehls.bit.bin` (the bitstream), `ehls.dtbo`
      (the device tree overlay), `ehls_map.etf` (`EHLS.Nerves.Map`);
    * `dir:` that directory itself instead;
    * `name:` the process's name (default: this module).

  It puts the two files into `/lib/firmware`, applies the overlay (the kernel then loads the bitstream, sets the clock
  and the width of the bus, and makes a uio device of the registers), checks that the FPGA says it is this build, and only
  then attaches it for `EHLS.Nerves.IO`. Nothing touches the FPGA before: an access while it is not configured can hang the
  CPU.

  Each CPU end of the circuits (an instance's input or output) takes a huge page of 2 MiB, for its DMA. The kernel
  may have none when the memory is fragmented (`{:huge_pages, _}`); they are kept when this process stops, so that it can start again. The circuits' interrupt goes to
  `EHLS.Nerves.Events`, which this process starts and stops.

  One per system. dfx-mgr must not run beside it: both load the FPGA.
  """
  use GenServer
  require Logger
  alias EHLS.Nerves.{Events, IO, Map}

  @overlay "/sys/kernel/config/device-tree/overlays/ehls"
  @firmware "/lib/firmware"

  def start_link(opts), do: GenServer.start_link(__MODULE__, opts, name: Keyword.get(opts, :name, __MODULE__))

  @doc "The map of the circuits loaded (`EHLS.Nerves.Map`): its `sys_clk_hz`, for one."
  def map(server \\ __MODULE__), do: GenServer.call(server, :map)

  @impl true
  def init(opts) do
    Process.flag(:trap_exit, true)
    dir = opts[:dir] || Path.join(:code.priv_dir(Keyword.fetch!(opts, :otp_app)), "ehls")
    # one killed without its terminate/2 leaves both behind
    unload()

    case load(dir) do
      {:ok, map} ->
        Logger.info("ehls: FPGA loaded, #{map.identifier}")
        {:ok, map}

      {:error, reason} ->
        unload()
        {:stop, reason}
    end
  end

  @impl true
  def handle_call(:map, _from, map), do: {:reply, map, map}

  @impl true
  # without its Events the circuits' messages would not come (System.cmd's port says its exit here too)
  def handle_info({:EXIT, pid, reason}, map) when is_pid(pid), do: {:stop, reason, map}
  def handle_info(_, map), do: {:noreply, map}

  @impl true
  def terminate(_reason, _map), do: unload()

  # first the interrupt, then the calls (detach waits for those running), then the overlay
  defp unload do
    Events.stop()
    :ok = IO.detach()
    if File.dir?(@overlay), do: File.rmdir!(@overlay)
    :ok
  end

  defp load(dir) do
    map = Map.read!(Path.join(dir, "ehls_map.etf"))
    for f <- ["ehls.bit.bin", "ehls.dtbo"], do: File.cp!(Path.join(dir, f), Path.join(@firmware, f))
    {_, _} = System.cmd("modprobe", ["uio_pdrv_genirq", "of_id=generic-uio"], stderr_to_stdout: true)

    with :ok <- step(:overlay, File.mkdir(@overlay)),
         :ok <- step(:overlay, File.write(Path.join(@overlay, "path"), "ehls.dtbo")),
         :ok <- expect(:overlay, Path.join(@overlay, "status"), "applied"),
         :ok <- expect(:fpga_manager, "/sys/class/fpga_manager/fpga0/state", "operating"),
         {:ok, dev} <- uio(map.base, 40),
         :ok <- huge_pages(length(map.ends), map.readers),
         :ok <- step(:attach, apply(IO, :attach, [String.to_charlist(dev) | Map.attach_args(map)])),
         :ok <- identified(map),
         {:ok, _} <- Events.start_link([]) do
      # (what calls of the circuits before left for the next)
      EHLS.__all_anew__()
      {:ok, map}
    end
  end

  defp step(_what, :ok), do: :ok
  defp step(_what, {:ok, value}), do: {:ok, value}
  defp step(what, {:error, why}), do: {:error, {what, why}}

  defp expect(what, path, value) do
    case File.read(path) do
      {:ok, s} -> if String.trim(s) == value, do: :ok, else: {:error, {what, String.trim(s), dmesg()}}
      {:error, why} -> {:error, {what, why}}
    end
  end

  # Huge pages of 2 MiB: one for each CPU end, which Linux keeps for whoever has the FPGA next, and those of the circuits' data on
  # demand, up to as many as this, which it takes back once they are not used
  defp huge_pages(0, []), do: :ok

  defp huge_pages(ends, _readers) do
    dir = "/sys/kernel/mm/hugepages/hugepages-2048kB"
    kept = Path.join(dir, "nr_hugepages")

    with :ok <- step(:huge_pages, File.write(Path.join(dir, "nr_overcommit_hugepages"), "4096")),
         {:ok, now} <- step(:huge_pages, File.read(kept)),
         do:
           if(String.to_integer(String.trim(now)) < ends, do: step(:huge_pages, File.write(kept, "#{ends}")), else: :ok)
  end

  defp identified(map) do
    case IO.identifier(map.identifier_at) do
      id when id == map.identifier -> :ok
      other -> {:error, {:another_design, loaded: other, expected: map.identifier}}
    end
  end

  # the overlay's device by its address: the PS may have uio devices of its own
  defp uio(_base, 0), do: {:error, :no_uio_device}

  defp uio(base, tries) do
    found =
      Enum.find(Path.wildcard("/sys/class/uio/uio*"), fn d ->
        with {:ok, a} <- File.read(Path.join(d, "maps/map0/addr")),
             {^base, ""} <- a |> String.trim() |> String.replace_prefix("0x", "") |> Integer.parse(16),
             do: true,
             else: (_ -> false)
      end)

    dev = found && Path.join("/dev", Path.basename(found))

    if dev && File.exists?(dev) do
      {:ok, dev}
    else
      Process.sleep(50)
      uio(base, tries - 1)
    end
  end

  defp dmesg do
    {out, _} = System.cmd("dmesg", [], stderr_to_stdout: true)
    out |> String.split("\n", trim: true) |> Enum.take(-10)
  end
end

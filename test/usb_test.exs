defmodule EHLS.Nerves.USBTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{IO, Map, USB}

  # register 0 is the engine's `run`; register 1 counts what the model (c_src/model.h) was given back, 2 unplugs its device,
  # 3 is another engine's `run`
  @map %Map{
    base: 0xA0000000,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 1,
    peek_stages: 0,
    regs: [0x100, 0x2D4, 0x2D8, 0x104],
    mems: [],
    ends: [],
    readers: [],
    interrupt: nil
  }

  defp attach, do: :ok = apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(@map)])
  defp take(endpoints \\ [{0x81, 0}]), do: IO.usb_take(1, 9, 0, endpoints, 16, 16384)
  defp given_back, do: IO.reg_read(1)

  setup do
    attach()
    on_exit(&IO.detach/0)
    IO.reg_write(0, 0)
    {:ok, before: given_back()}
  end

  test "an endpoint taken: its addresses; given back once", %{before: n} do
    assert {:ok, taken, [at]} = take()
    assert at.transfer_ring == 0x804071000 and at.doorbell == 0xFE2004F0 and at.event_trbs == 256
    assert IO.usb_run(taken) == :ok
    assert IO.reg_read(0) == 1
    assert IO.usb_give_back(taken) == :ok
    # the kernel wrote the engine's register, by its physical address
    assert IO.reg_read(0) == 0
    assert IO.usb_give_back(taken) == :ok
    assert given_back() == n + 1
    assert {:ok, taken, _} = take()
    IO.usb_give_back(taken)
  end

  test "one at a time; a device that is not there; an engine that runs" do
    assert {:ok, taken, _} = take()
    assert take() == {:error, :ebusy}
    IO.usb_give_back(taken)
    assert IO.usb_take(1, 8, 0, [{0x81, 0}], 16, 16384) == {:error, :enodev}
    IO.reg_write(0, 1)
    assert take() == {:error, :ebusy}

    for bad <- [[{0x81, 7}], [], [0x81], [{0x81, 0}, {0x02, 3}, {0x82, 0}], {0x81, 0}],
        do: assert_raise(ArgumentError, fn -> take(bad) end)

    assert_raise ArgumentError, fn -> IO.usb_give_back(make_ref()) end
  end

  test "an IN and an OUT together: both started, both stopped, given back once", %{before: n} do
    assert {:ok, taken, [i, o]} = take([{0x81, 0}, {0x02, 3}])
    assert i.doorbell_value == 3 and o.doorbell_value == 4 and i.interrupter_number != o.interrupter_number
    assert IO.usb_run(taken) == :ok
    assert {IO.reg_read(0), IO.reg_read(3)} == {1, 1}
    assert take([{0x02, 3}]) == {:error, :ebusy}
    assert IO.usb_give_back(taken) == :ok
    assert {IO.reg_read(0), IO.reg_read(3), given_back()} == {0, 0, n + 1}
    # the second is not there: the first goes back too
    assert take([{0x81, 0}, {0x03, 3}]) == {:error, :einval}
    assert given_back() == n + 2
  end

  test "the engine does not start once its device or the endpoint is gone" do
    assert {:ok, taken, _} = take()
    IO.reg_write(2, 1)
    assert IO.usb_run(taken) == {:error, :enodev}
    assert IO.reg_read(0) == 0
    IO.reg_write(2, 0)
    IO.usb_give_back(taken)
    assert IO.usb_run(taken) == {:error, :enodev}
    assert IO.reg_read(0) == 0
  end

  test "the process that held it has died: given back", %{before: n} do
    {pid, ref} =
      spawn_monitor(fn ->
        {:ok, taken, _} = take()
        send(self(), taken)
        exit(:killed)
      end)

    assert_receive {:DOWN, ^ref, _, ^pid, _}
    assert Enum.any?(1..100, fn _ -> given_back() == n + 1 || Process.sleep(10) == :never end)
  end

  test "it stays the process', though nothing refers to it", %{before: n} do
    test = self()

    {pid, ref} =
      spawn_monitor(fn ->
        {:ok, _, _} = take()
        :erlang.garbage_collect()
        send(test, {:collected, given_back(), take()})
        receive do: (:end -> :ok)
      end)

    assert_receive {:collected, ^n, {:error, :ebusy}}
    send(pid, :end)
    assert_receive {:DOWN, ^ref, _, ^pid, :normal}
    assert Enum.any?(1..100, fn _ -> given_back() == n + 1 || Process.sleep(10) == :never end)
  end

  test "detach gives it back before the FPGA goes, and once", %{before: n} do
    assert {:ok, taken, _} = take()
    assert IO.detach() == :ok
    # (the model aborts when it is given back without an FPGA)
    assert IO.usb_give_back(taken) == :ok
    attach()
    assert given_back() == n + 1
  end

  @tag :tmp_dir
  test "devices/1 as Linux lists them", %{tmp_dir: dir} do
    for {port, files} <- [
          {"1-1.3", idVendor: "0bda\n", idProduct: "2838\n", busnum: "1\n", devnum: "4\n"},
          {"usb1", idVendor: "1d6b\n", idProduct: "0002\n", busnum: "1\n", devnum: "1\n"},
          {"1-1.3:1.0", bInterfaceNumber: "00\n"}
        ] do
      File.mkdir_p!(Path.join(dir, port))
      for {f, text} <- files, do: File.write!(Path.join([dir, port, "#{f}"]), text)
    end

    assert USB.devices(dir) == [
             %{vendor: 0x0BDA, product: 0x2838, bus: 1, device: 4, port: "1-1.3"},
             %{vendor: 0x1D6B, product: 0x0002, bus: 1, device: 1, port: "usb1"}
           ]
  end

  test "open and the transfers' arguments" do
    assert USB.open(0xFFFF, 0xFFFF) == {:error, :enodev}
    assert USB.open(%{bus: 999, device: 999}) == {:error, :enoent}
    # a file that is no USB device
    assert {:ok, file} = USB.open_file(~c"/dev/null")
    dev = %USB{bus: 1, device: 1, file: file}
    assert {:error, _} = USB.control_in(dev, 0xC0, 0, 0, 0, 1)
    assert {:error, _} = USB.control_out(dev, 0x40, 0, 0, 0, <<1>>)
    assert_raise ArgumentError, fn -> USB.control_out(dev, 0x40, 0, 0x10000, 0, <<1>>) end
    assert_raise ArgumentError, fn -> USB.control_in(dev, 0xC0, 0, 0, 0, 5000) end
  end
end

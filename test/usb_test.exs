defmodule EHLS.Nerves.USBTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{IO, Map, USB}

  # register 0 is the engine's `run`; register 1 counts what the model (c_src/model.h) was given back, 2 unplugs its device
  @map %Map{
    base: 0xA0000000,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 1,
    peek_stages: 0,
    regs: [0x100, 0x2D4, 0x2D8],
    mems: [],
    ends: [],
    interrupt: nil
  }

  defp attach, do: :ok = apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(@map)])
  defp take, do: IO.usb_take(1, 9, 0, 0x81, 16, 16384, 0)
  defp given_back, do: IO.reg_read(1)

  setup do
    attach()
    on_exit(&IO.detach/0)
    IO.reg_write(0, 0)
    {:ok, before: given_back()}
  end

  test "an endpoint taken: its addresses; given back once", %{before: n} do
    assert {:ok, taken, at} = take()
    assert at.transfer_ring == 0x804061000 and at.doorbell == 0xFE2004F0 and at.event_trbs == 256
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
    assert IO.usb_take(1, 8, 0, 0x81, 16, 16384, 0) == {:error, :enodev}
    IO.reg_write(0, 1)
    assert take() == {:error, :ebusy}
    assert_raise ArgumentError, fn -> IO.usb_take(1, 9, 0, 0x81, 16, 16384, 7) end
    assert_raise ArgumentError, fn -> IO.usb_give_back(make_ref()) end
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

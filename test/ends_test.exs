defmodule EHLS.Nerves.EndsTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{IO, Map}

  # c_src/model.h: ends 0 (in) and 1 (out) are an instance that gives back the bytes it takes, 2 and 3 another; the
  # register 0 lets their DMA engines move up to that many words each
  @run 0
  @all 0xFFFFFFFF
  @mib 1024 * 1024
  @map %Map{
    base: 0,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 4,
    peek_stages: 4,
    regs: [0x2C0],
    mems: [],
    ends: for(e <- 0..3, do: for(r <- 0..4, do: 0x300 + 0x20 * e + 4 * r)),
    readers: [],
    interrupt: 1
  }

  # the test's process is the one that takes the interrupt, as EHLS.Nerves.FPGA is
  setup do
    :ok = attach()
    on_exit(&IO.detach/0)
  end

  defp attach(map \\ @map) do
    :ok = apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(map)])
    taken()
  end

  defp taken do
    with {:ok, []} <- IO.interrupt(), do: :ok
  end

  defp run(words \\ @all), do: IO.reg_write(@run, words)

  defp interrupt(timeout \\ 1000) do
    receive do
      {:select, _, _, :ready_input} -> taken()
    after
      timeout -> :none
    end
  end

  defp quiet, do: refute_receive({_, _, _}, 20)

  test "a binary there and back: the messages at the interrupt, not before" do
    data = :crypto.strong_rand_bytes(1000)
    assert IO.end_request(1, 0, :radio, :out, 1000) == :ok
    assert IO.end_send(0, 0, :radio, :in, data) == :ok
    quiet()
    run()
    refute_received {:radio, _, _}
    assert interrupt() == :ok
    assert_received {:radio, :in, :sent}
    assert_received {:radio, :out, ^data}
    # nothing more
    assert interrupt(20) == :none
    quiet()
  end

  test "every size: also not whole words, and the longest" do
    for n <- [1, 2, 3, 4, 5, 63, 64, 65, 4095, 262_145, @mib] do
      data = :crypto.strong_rand_bytes(n)
      assert IO.end_send(0, 0, :i, :in, data) == :ok
      assert IO.end_request(1, 0, :i, :out, n) == :ok
      run()
      run()
      while_waiting(fn -> assert_receive {:i, :out, ^data}, 0 end)
      assert_receive {:i, :in, :sent}
    end
  end

  # interrupts until `f` passes
  defp while_waiting(f) do
    f.()
  rescue
    _ in ExUnit.AssertionError ->
      assert interrupt() == :ok
      while_waiting(f)
  end

  test "an end takes the transfer in progress and the next, which starts by itself" do
    [a, b, c] = for _ <- 1..3, do: :crypto.strong_rand_bytes(400)
    assert IO.end_send(0, 0, :i, :a, a) == :ok
    assert IO.end_send(0, 0, :i, :b, b) == :ok
    assert IO.end_send(0, 0, :i, :c, c) == :busy
    assert IO.end_request(1, 0, :i, :x, 400) == :ok
    assert IO.end_request(1, 0, :i, :y, 400) == :ok
    assert IO.end_request(1, 0, :i, :z, 400) == :busy

    run()
    assert interrupt() == :ok
    assert_received {:i, :a, :sent}
    assert_received {:i, :x, ^a}
    refute_received {:i, _, _}
    # b is in progress now, so there is room for c
    assert IO.end_send(0, 0, :i, :c, c) == :ok
    assert IO.end_request(1, 0, :i, :z, 400) == :ok
    run()
    assert interrupt() == :ok
    assert_received {:i, :b, :sent}
    assert_received {:i, :y, ^b}
    run()
    assert interrupt() == :ok
    assert_received {:i, :c, :sent}
    assert_received {:i, :z, ^c}
  end

  test "an input's next transfer must leave as many bytes unused in its last word; an output's need not" do
    assert IO.end_send(0, 0, :i, :a, <<1, 2, 3>>) == :ok
    assert IO.end_send(0, 0, :i, :b, <<1, 2, 3, 4>>) == :busy
    assert IO.end_send(0, 0, :i, :b, <<4, 5, 6, 7, 8, 9, 10>>) == :ok
    assert IO.end_request(1, 0, :i, :x, 4) == :ok
    assert IO.end_request(1, 0, :i, :y, 6) == :ok
    for _ <- 1..3, do: {run(), interrupt(50)}
    assert_received {:i, :x, <<1, 2, 3, 4>>}
    assert_received {:i, :y, <<5, 6, 7, 8, 9, 10>>}
  end

  test "cancel: no message, and the end takes the next transfer at once" do
    assert IO.end_request(1, 0, :i, :x, 400) == :ok
    assert IO.end_request(1, 0, :i, :y, 400) == :ok
    assert IO.end_cancel(1) == :ok
    assert IO.end_cancel(1) == :ok
    assert IO.end_send(0, 0, :i, :a, <<1, 2, 3, 4>>) == :ok
    assert IO.end_request(1, 0, :i, :z, 4) == :ok
    run()
    run()
    assert interrupt() == :ok
    assert_received {:i, :z, <<1, 2, 3, 4>>}
    assert_received {:i, :a, :sent}
    refute_received {:i, _, _}
  end

  test "cancelled just as it finished: its interrupt is not taken for the next transfer's" do
    assert IO.end_send(0, 0, :i, :a, <<1, 2, 3, 4>>) == :ok
    run()
    assert IO.end_cancel(0) == :ok
    assert IO.end_send(0, 0, :i, :b, <<5, 6, 7, 8>>) == :ok
    assert interrupt() == :ok
    refute_received {:i, _, _}
    run()
    assert interrupt() == :ok
    assert_received {:i, :b, :sent}
    refute_received {:i, _, _}
  end

  test "a stopped instance's ends; ends, sizes and names that are none" do
    assert IO.pipe_enable(0, false) == :ok
    assert IO.end_send(0, 0, :i, :a, <<1>>) == :stopped
    assert IO.end_request(1, 0, :i, :a, 1) == :stopped
    assert IO.pipe_enable(0, true) == :ok

    for f <- [
          fn -> IO.end_send(4, 0, :i, :a, <<1>>) end,
          fn -> IO.end_send(0, 32, :i, :a, <<1>>) end,
          fn -> IO.end_send(0, 0, :i, :a, <<>>) end,
          fn -> IO.end_send(0, 0, "i", :a, <<1>>) end,
          fn -> IO.end_send(0, 0, :i, :a, :binary.copy(<<0>>, @mib + 1)) end,
          fn -> IO.end_request(1, 0, :i, :a, 0) end,
          fn -> IO.end_request(1, 0, :i, :a, @mib + 1) end,
          fn -> IO.end_request(1, 0, :i, :a, -1) end,
          fn -> IO.end_cancel(4) end
        ],
        do: assert_raise(ArgumentError, f)
  end

  test "the process that asked has gone: the end is free all the same" do
    Task.await(Task.async(fn -> IO.end_send(0, 0, :i, :a, <<1, 2, 3, 4>>) end))
    run()
    assert interrupt() == :ok
    assert IO.end_send(0, 0, :i, :b, <<5, 6, 7, 8>>) == :ok
    assert IO.end_send(0, 0, :i, :c, <<5, 6, 7, 8>>) == :ok
  end

  # as an application has it: a process for the interrupts, one per instance, and the circuits going on by themselves
  defp by_itself(f) do
    test = self()

    irq =
      spawn_link(fn ->
        :ok = attach()
        send(test, :attached)
        interrupts()
      end)

    assert_receive :attached
    clock = spawn_link(fn -> ticks() end)
    f.()

    for p <- [clock, irq] do
      ref = Process.monitor(p)
      Process.unlink(p)
      Process.exit(p, :kill)
      assert_receive {:DOWN, ^ref, _, _, _}
    end
  end

  test "two instances at once, each its own bytes", do: by_itself(&both/0)

  defp both do
    for {i, o} <- [{0, 1}, {2, 3}] do
      Task.async(fn ->
        for k <- 1..400 do
          data = :crypto.strong_rand_bytes(4 * :rand.uniform(500))
          assert IO.end_request(o, 0, :i, k_atom(k), byte_size(data)) == :ok
          assert IO.end_send(i, 0, :i, :in, data) == :ok
          tag = k_atom(k)
          assert_receive {:i, ^tag, ^data}, 5000
          assert_receive {:i, :in, :sent}, 5000
        end
      end)
    end
    |> Task.await_many(60_000)
  end

  test "cancelled while its interrupt is taken: the next transfer does not end with it" do
    by_itself(fn ->
      for _ <- 1..4000 do
        assert IO.end_request(1, 0, :i, :short, 4) == :ok
        assert IO.end_send(0, 0, :i, :in, <<1, 2, 3, 4>>) == :ok
        # somewhere around the interrupt
        wait_us(:rand.uniform(300))
        IO.end_cancel(1)
        # more than there will ever be
        assert IO.end_request(1, 0, :i, :long, 4000) == :ok
        assert_receive {:i, :in, :sent}, 1000
        assert IO.end_send(0, 0, :i, :in, <<1, 2, 3, 4>>) == :ok
        assert_receive {:i, :in, :sent}, 1000
        refute_received {:i, :long, _}
        IO.end_cancel(1)
      end
    end)
  end

  defp wait_us(us) do
    until = System.monotonic_time(:microsecond) + us
    Stream.repeatedly(fn -> System.monotonic_time(:microsecond) end) |> Enum.find(&(&1 >= until))
  end

  defp k_atom(k), do: if(rem(k, 2) == 0, do: :even, else: :odd)

  defp interrupts do
    :ok = interrupt(60_000)
    interrupts()
  end

  defp ticks do
    run(50)
    ticks()
  end

  test "detach with transfers in flight, and attached again" do
    for _ <- 1..50 do
      assert IO.end_send(0, 0, :i, :a, <<1, 2, 3, 4>>) == :ok
      assert IO.end_request(1, 0, :i, :x, 400) == :ok
      IO.detach()
      :ok = attach()
    end

    quiet()
    assert IO.end_send(0, 0, :i, :a, <<1, 2, 3, 4>>) == :ok
    run()
    while_waiting(fn -> assert_receive {:i, :a, :sent}, 0 end)
  end

  test "attach: no page for every end; ends without the event registers; addresses outside" do
    # (the model has 8 pages)
    nine = for _ <- 1..9, do: hd(@map.ends)
    assert {:error, {:huge_pages, n}} = attach_only(%{@map | ends: nine})
    assert n in 7..8
    assert catch_error(IO.pipe_enable(0, true)) == :fpga_not_loaded
    # not before EHLS.Nerves.FPGA has checked the design and calls interrupt/0
    :ok = attach_only(@map)
    assert catch_error(IO.end_send(0, 0, :i, :a, <<1>>)) == :fpga_not_loaded
    assert_raise ArgumentError, fn -> attach_only(%{@map | csrs: List.replace_at(@map.csrs, 20, nil)}) end
    assert_raise ArgumentError, fn -> attach_only(%{@map | ends: [[0x300, 0x304, 0x308, 0x30C, 0x10000]]}) end
  end

  defp attach_only(map), do: apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(map)])
end

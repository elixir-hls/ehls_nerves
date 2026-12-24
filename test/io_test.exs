defmodule EHLS.Nerves.IOTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{IO, Map}

  # the model of c_src/model.h: register r of Map.csrs/0 at 4 * r, the packages' registers and memories after them
  @map %Map{
    base: 0,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 4,
    peek_stages: 4,
    regs: [0x100, 0x104],
    mems: [{0x1000, 0x4000, true}, {0x5000, 16, false}],
    ends: [],
    readers: [],
    interrupt: nil
  }

  defp attach(map \\ @map), do: apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(map)])

  setup do
    :ok = attach()
    on_exit(&IO.detach/0)
  end

  test "before attach and after detach every call raises fpga_not_loaded" do
    IO.detach()

    for f <- [
          fn -> IO.pipe_enable(0, true) end,
          fn -> IO.level_start(0, 0, [1]) end,
          fn -> IO.end_push(0, 0, [1]) end,
          fn -> IO.peek(0, 1) end,
          fn -> IO.mem_read(1, 0, 1) end,
          fn -> IO.reg_read(0) end,
          fn -> IO.reg_write(0, 1) end,
          fn -> IO.memory_read(0, 0, 4) end,
          fn -> IO.memory_write(0, 0, <<0::32>>) end,
          fn -> IO.identifier(0x8000) end,
          fn -> IO.end_send(0, 0, :a, :b, <<1>>) end,
          fn -> IO.end_request(0, 0, :a, :b, 1) end,
          fn -> IO.end_cancel(0) end,
          fn -> IO.interrupt() end,
          fn -> IO.usb_take(1, 9, 0, [{0x81, 0}], 16, 16384) end
        ],
        do: assert(catch_error(f.()) == :fpga_not_loaded)
  end

  test "pipe_enable: its bit only; numbers past the instances are refused" do
    assert IO.pipe_enable(1, false) == :ok
    assert IO.level_start(0, 1, [1, 2]) == :stopped
    assert IO.end_push(0, 1, [1]) == :stopped
    assert is_integer(IO.level_start(0, 0, [1, 2]))
    assert IO.pipe_enable(1, true) == :ok
    assert is_integer(IO.level_start(0, 1, [1, 2]))
    assert_raise ArgumentError, fn -> IO.pipe_enable(4, true) end
    assert_raise ArgumentError, fn -> IO.pipe_enable(0, 1) end
  end

  test "levels: started with the arguments' low 32 bits, the count and the result by peek" do
    assert IO.level_start(0, 0, [40, 2]) == 1
    assert IO.peek(2, 2) == [1, 42]
    assert IO.level_start(0, 0, [-1, 0xFFFFFFFFFFFFFFFF]) == 2
    assert IO.peek(2, 2) == [2, 0xFFFFFFFE]
    assert_raise ArgumentError, fn -> IO.level_start(0, 0, [1, :a]) end
    assert_raise ArgumentError, fn -> IO.level_start(0, 0, [1 | 2]) end
    # nothing written by the calls refused
    assert IO.peek(2, 2) == [2, 0xFFFFFFFE]
  end

  test "peek: the words; a stage that does not get through its element is read all the same" do
    assert IO.peek(1, 3) == [1000, 1001, 1002]
    assert IO.peek(3, 2) == [3000, 3001]
    assert_raise ArgumentError, fn -> IO.peek(4, 1) end
    assert_raise ArgumentError, fn -> IO.peek(0, 0) end
  end

  test "mem_read: short and long, a stage without a memory refused" do
    assert IO.mem_read(1, 5, 3) == [0x10005, 0x10006, 0x10007]
    assert IO.mem_read(1, 0, 2000) == Enum.map(0..1999, &(0x10000 + &1))
    assert_raise ArgumentError, fn -> IO.mem_read(0, 0, 1) end
    assert_raise ArgumentError, fn -> IO.mem_read(1, 65535, 2) end
  end

  test "end_push: whole elements until the FIFO is full" do
    for i <- 1..8, do: assert(IO.end_push(0, 0, [i, -i]) == :ok)
    assert IO.end_push(0, 0, [9, 9]) == :full
    # where the model keeps them: words 64 on, the two registers of the map
    assert IO.reg_read(0) == 1
    assert IO.reg_read(1) == 0xFFFFFFFF
  end

  test "registers and memories: values, ranges, read only" do
    assert IO.reg_write(1, -2) == :ok
    assert IO.reg_read(1) == 0xFFFFFFFE
    assert_raise ArgumentError, fn -> IO.reg_read(2) end

    for n <- [4, 0x4000] do
      bin = :crypto.strong_rand_bytes(n)
      assert IO.memory_write(0, 0, bin) == :ok
      assert IO.memory_read(0, 0, n) == bin
    end

    assert IO.memory_write(0, 8, <<1, 2, 3, 4>>) == :ok
    assert IO.memory_read(0, 8, 4) == <<1, 2, 3, 4>>
    assert_raise ArgumentError, fn -> IO.memory_read(0, 0x4000, 4) end
    assert_raise ArgumentError, fn -> IO.memory_read(0, 2, 4) end
    assert_raise ArgumentError, fn -> IO.memory_write(0, 0, <<1, 2, 3>>) end
    assert_raise ArgumentError, fn -> IO.memory_write(1, 0, <<0::32>>) end
    assert IO.memory_read(1, 0, 16) == <<0::128>>
  end

  test "attach refuses addresses outside the window" do
    assert_raise ArgumentError, fn -> attach(%{@map | regs: [0x10000]}) end
    assert_raise ArgumentError, fn -> attach(%{@map | mems: [{0xF000, 0x2000, true}]}) end
    assert_raise ArgumentError, fn -> attach(%{@map | csrs: List.replace_at(@map.csrs, 3, 2)}) end
  end

  test "registers the SoC does not have: badarg" do
    :ok = attach(%{@map | csrs: Enum.map(0..27, &if(&1 < 2, do: 4 * &1))})
    assert IO.pipe_enable(0, false) == :ok

    for f <- [
          fn -> IO.peek(0, 1) end,
          fn -> IO.level_start(0, 0, [1]) end,
          fn -> IO.end_push(0, 0, [1]) end,
          fn -> IO.mem_read(1, 0, 1) end
        ],
        do: assert_raise(ArgumentError, f)
  end

  test "several processes at once: each sequence reads its own selection" do
    jobs = [
      fn _ -> assert IO.peek(0, 3) == [0, 1, 2] end,
      fn _ -> assert IO.peek(1, 3) == [1000, 1001, 1002] end,
      fn i -> assert IO.mem_read(1, i, 2) == [0x10000 + i, 0x10001 + i] end,
      fn i -> assert IO.level_start(1, 0, [i, i]) == i end
    ]

    jobs |> Enum.map(fn f -> Task.async(fn -> for(i <- 1..3000, do: f.(i)) end) end) |> Task.await_many(60_000)
  end

  test "detach while others call: they get fpga_not_loaded, no crash" do
    tasks =
      for _ <- 1..4 do
        Task.async(fn ->
          for _ <- 1..3000 do
            try do
              IO.peek(1, 2) == [1000, 1001] || flunk("another stage's words")
            rescue
              e in ErlangError -> e.original == :fpga_not_loaded || reraise(e, __STACKTRACE__)
            end
          end
        end)
      end

    for _ <- 1..200 do
      IO.detach()
      :ok = attach()
    end

    Task.await_many(tasks, 60_000)
  end
end

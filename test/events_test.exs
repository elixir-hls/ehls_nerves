defmodule EHLS.Nerves.EventsTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{Events, IO, Map}

  # c_src/model.h: a write to @event is an event of the topic in @topic, which came @ago cycles (100 MHz) before
  @event 0
  @topic 1
  @ago 2
  @ends_bit 3
  @run 4
  @map %Map{
    base: 0,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 4,
    peek_stages: 4,
    regs: [0x2C4, 0x2C8, 0x2CC, 0x2D0, 0x2C0],
    mems: [],
    ends: for(e <- 0..3, do: for(r <- 0..4, do: 0x300 + 0x20 * e + 4 * r)),
    readers: [],
    interrupt: 1
  }

  setup do
    :ok = attach(@map)
    on_exit(&IO.detach/0)
    start_supervised!(Events)
    :ok
  end

  defp attach(map), do: apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(map)])

  # as EHLS.PubSub.subscribe/2 does
  defp subscribe(topic, name, opts \\ []) do
    {bits, signed} = opts[:type] || {32, false}
    IO.event_subscribe(topic, name, bits, signed, opts[:pid] || self(), opts[:active] || -1, opts[:timestamps] || false)
  end

  defp event(topic, value) do
    IO.reg_write(@topic, topic)
    IO.reg_write(@event, value)
  end

  # the events before are with their subscribers
  defp settled do
    test = self()
    task = Task.async(fn -> subscribe(255, :settled) && send(test, :ready) && receive(do: ({:settled, 0} -> :ok)) end)
    assert_receive :ready
    event(255, 0)
    Task.await(task)
  end

  test "each event, in order, to those subscribed to its topic, from their subscribing on" do
    event(3, 99)
    settled()
    assert subscribe(3, :door) == :ok
    for v <- 1..1000, do: {event(3, v), event(4, v), if(rem(v, 50) == 0, do: settled())}
    for v <- 1..1000, do: assert_received({:door, ^v})
    refute_received _
  end

  test "values by their type" do
    subscribe(1, :s5, type: {5, true})
    subscribe(2, :u5, type: {5, false})
    subscribe(3, :s32, type: {32, true})
    subscribe(4, :u32)
    for t <- 1..4, v <- [0x0F, 0x1F, 0xFFFFFFF0], do: event(t, v)
    settled()
    for v <- [15, -1, -16], do: assert_received({:s5, ^v})
    for v <- [15, 31, 16], do: assert_received({:u5, ^v})
    for v <- [15, 31, -16], do: assert_received({:s32, ^v})
    for v <- [15, 31, 0xFFFFFFF0], do: assert_received({:u32, ^v})
  end

  test "timestamps: when the event came, on the BEAM's clock, however long it waited" do
    subscribe(1, :t, timestamps: true)

    for ago <- [0, 5_000, 40_000_000] do
      IO.reg_write(@ago, ago * 100)
      before = System.monotonic_time(:microsecond)
      event(1, 7)
      later = System.monotonic_time(:microsecond)
      assert_receive {:t, 7, us}
      assert us >= before - ago - 50 and us <= later - ago + 50
    end
  end

  test "active: the next n, then 16 kept, the others counted" do
    subscribe(1, :a, active: 2)
    for v <- 1..25, do: event(1, v)
    settled()
    assert_received {:a, 1}
    assert_received {:a, 2}
    refute_received _

    subscribe(1, :a, active: 1)
    assert Process.info(self(), :messages) == {:messages, [{:ehls_lost, :a, 7}, {:a, 3}]}
    subscribe(1, :a, active: 3, timestamps: true)
    event(1, 26)
    settled()
    subscribe(1, :a)
    event(1, 27)
    settled()

    assert [_, _, {:a, 4, _}, {:a, 5, _}, {:a, 6, _} | rest] = Process.info(self(), :messages) |> elem(1)
    assert rest == for(v <- Enum.to_list(7..18) ++ [26, 27], do: {:a, v})
  end

  test "any number of processes; no more after unsubscribing, or for one that has gone" do
    test = self()

    pids =
      for i <- 1..10 do
        spawn_link(fn ->
          subscribe(1, :n)
          send(test, {:ready, i})
          for _ <- 1..2, do: receive(do: ({:n, v} -> send(test, {i, v})))
        end)
      end

    for i <- 1..10, do: assert_receive({:ready, ^i})
    subscribe(1, :n)
    event(1, 5)
    for i <- 1..10, do: assert_receive({^i, 5})
    assert_receive {:n, 5}
    assert map_size(:sys.get_state(Events)) == 11
    IO.event_unsubscribe(1, self())
    IO.event_unsubscribe(1, self())
    event(1, 6)
    for i <- 1..10, do: assert_receive({^i, 6})
    for p <- pids, do: {Process.monitor(p), assert_receive({:DOWN, _, _, ^p, _})}
    settled()
    refute_received {:n, _}
    # settled's own may still be going
    assert :sys.get_state(Events) |> Elixir.Map.keys() |> Enum.reject(&match?({255, _}, &1)) == []
  end

  test "more at once than one interrupt takes" do
    subscribe(1, :many)
    :sys.suspend(Events)
    for v <- 1..256, do: event(1, v)
    :sys.resume(Events)
    settled()
    for v <- 1..256, do: assert_received({:many, ^v})
  end

  test "beside a transfer, whose message goes to its own process" do
    subscribe(1, :e)
    assert IO.end_send(0, 0, :i, :in, <<1, 2, 3, 4>>) == :ok
    event(1, 1)
    IO.reg_write(@run, 1)
    assert_receive {:i, :in, :sent}
    assert_receive {:e, 1}
  end

  test "circuits with events and no CPU end" do
    stop_supervised!(Events)
    :ok = attach(%{@map | ends: []})
    IO.reg_write(@ends_bit, 1)
    start_supervised!(Events)
    subscribe(1, :e)
    event(1, 8)
    assert_receive {:e, 8}
  end

  test "circuits without events: a map with some of the queue's registers only is refused" do
    assert_raise ArgumentError, fn -> attach(%{@map | csrs: List.replace_at(@map.csrs, 26, nil)}) end
    assert attach(%{@map | csrs: Enum.map(0..27, &if(&1 < 22, do: 4 * &1))}) == :ok
  end

  test "not loaded: subscribing raises as any other call" do
    stop_supervised!(Events)
    assert Events.stop() == :ok
    assert catch_error(subscribe(1, :e)) == :fpga_not_loaded
    assert catch_error(IO.event_unsubscribe(1, self())) == :fpga_not_loaded
  end
end

defmodule EHLS.Nerves.Events do
  @moduledoc """
  The process that takes the circuits' interrupt: at each one the finished transfers' messages go out (the NIF), and the
  events of the FPGA's queue go to the processes subscribed to their topics. `EHLS.Nerves.FPGA` starts it once the circuits
  are loaded and stops it before they are taken out.

  An application subscribes with `EHLS.PubSub.subscribe/2`, which has the messages and the options. Here any number of
  processes can subscribe to a topic; the subscription of one that has gone ends by itself. All end with this process: a
  subscriber comes after `EHLS.Nerves.FPGA` under `:rest_for_one`, and subscribes again as it starts again.
  """
  use GenServer
  alias EHLS.Nerves.IO

  # events kept for a subscriber whose `active` count has run out
  @held 16

  @doc false
  def start_link(_), do: GenServer.start_link(__MODULE__, nil, name: __MODULE__)

  @doc false
  def stop do
    GenServer.stop(__MODULE__)
  catch
    # none, or one that goes by itself
    :exit, _ -> :ok
  end

  @doc false
  def subscribe(topic, name, bits, signed, pid, active, stamps),
    do: call({:subscribe, topic, name, {bits, signed}, pid, active, stamps})

  @doc false
  def unsubscribe(topic, pid), do: call({:unsubscribe, topic, pid})

  # without the process there are no circuits: as any other call then
  defp call(request) do
    GenServer.call(__MODULE__, request)
  catch
    :exit, {reason, {GenServer, :call, _}} when reason in [:noproc, :normal, :shutdown] ->
      :erlang.error(:fpga_not_loaded)
  end

  # {topic, pid} => the subscription: its messages' name, the values' type, active (-1: every event; n: the next n, then
  # they are kept), stamps, what is kept (oldest first) and how many did not fit, the monitor
  @impl true
  def init(_), do: take_interrupt(%{})

  @impl true
  def handle_info({:select, _, _, :ready_input}, subs) do
    case take_interrupt(subs) do
      {:ok, subs} -> {:noreply, subs}
      {:stop, reason} -> {:stop, reason, subs}
    end
  end

  def handle_info({:DOWN, ref, :process, _, _}, subs), do: {:noreply, Map.reject(subs, fn {_, s} -> s.ref == ref end)}
  def handle_info(_, subs), do: {:noreply, subs}

  defp take_interrupt(subs) do
    case IO.interrupt() do
      {:ok, events} -> {:ok, Enum.reduce(events, subs, &event/2)}
      {:error, reason} -> {:stop, {:interrupt, reason}}
    end
  end

  @impl true
  def handle_call({:subscribe, topic, name, type, pid, active, stamps}, _from, subs) do
    # asked again: the options now, and what was kept, as far as `active` allows
    sub = subs[{topic, pid}] || %{ref: Process.monitor(pid), kept: [], lost: 0}
    sub = Map.merge(sub, %{name: name, type: type, active: active, stamps: stamps})
    if sub.lost > 0, do: send(pid, {:ehls_lost, name, sub.lost})
    sub = Enum.reduce(sub.kept, %{sub | kept: [], lost: 0}, fn {value, us}, sub -> give(sub, pid, value, us) end)
    {:reply, :ok, Map.put(subs, {topic, pid}, sub)}
  end

  def handle_call({:unsubscribe, topic, pid}, _from, subs) do
    {sub, subs} = Map.pop(subs, {topic, pid})
    if sub, do: Process.demonitor(sub.ref, [:flush])
    {:reply, :ok, subs}
  end

  defp event({topic, word, us}, subs) do
    Map.new(subs, fn
      {{^topic, pid} = key, sub} -> {key, give(sub, pid, value(sub.type, word), us)}
      other -> other
    end)
  end

  defp give(%{active: 0, kept: kept} = sub, _pid, _value, _us) when length(kept) == @held,
    do: %{sub | lost: sub.lost + 1}

  defp give(%{active: 0} = sub, _pid, value, us), do: %{sub | kept: sub.kept ++ [{value, us}]}

  defp give(sub, pid, value, us) do
    send(pid, if(sub.stamps, do: {sub.name, value, us}, else: {sub.name, value}))
    if sub.active > 0, do: %{sub | active: sub.active - 1}, else: sub
  end

  # the low bits of the queue's word
  defp value({bits, true}, word) do
    <<v::signed-size(bits)>> = <<word::size(bits)>>
    v
  end

  defp value({bits, false}, word), do: Bitwise.band(word, 2 ** bits - 1)
end

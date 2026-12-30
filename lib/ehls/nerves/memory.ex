defmodule EHLS.Nerves.Memory do
  @moduledoc """
  Memory that is there already, as an `EHLS.Memory` for circuits: a display's, say, into which a circuit then draws by itself.

  ```elixir
  @spec show(memory, stream(line), stream({u32, u32})) :: :ok
  definstance show(screen, lines, places) do
    write(screen, places, lines |> map(&pixels/1) |> chunk_every(960))
  end

  {:ok, _} = Agent.start_link(fn -> EHLS.Nerves.Memory.at(address, :u32, 1024 * 768) end, name: Screen)
  Agent.get(Screen, &show(&1, lines, places))    #=> :ok
  ```

  It is made and used in an `Agent`, as one of `EHLS.Memory.new/2`, but for the circuits only: the CPU reaches the memory its owner's way,
  and `EHLS.Memory.read/2` and `write/3` outside an instance raise.

  > #### The address is taken as it is {: .warning}
  >
  > Nothing can check that the memory there is the one meant. With a wrong address a circuit writes over other memory, the system's too.

  What owns the memory must keep it as long as a circuit may use it. A circuit has it from its first call with it until one with another memory, or until the
  instance is stopped, `show(:stop)`: only then may it be given back.
  """
  alias EHLS.Nerves.IO

  @page 2_097_152
  @most 1_073_741_824

  @doc """
  `count` elements of `type` (as for `EHLS.pack/2`) from the physical address on, a multiple of #{@page} (2 MiB), at most 1 GiB. The bytes stay as they are.

  A call with it raises where the circuits' port to the memory does not have the address.
  """
  def at(address, type, count) when is_integer(address) and address > 0 and is_integer(count) and count > 0 do
    layout = EHLS.Packing.bits!(type)
    bytes = count * EHLS.MemoryPlace.__size__(layout)
    said = "EHLS.Nerves.Memory.at(0x#{Integer.to_string(address, 16)}, #{inspect(type)}, #{count})"
    if rem(address, @page) != 0, do: raise(ArgumentError, "#{said}: the address is no multiple of 2 MiB (0x200000)")
    if bytes > @most, do: raise(ArgumentError, "#{said}: #{bytes} bytes are more than 1 GiB")
    unless match?({:module, _}, :code.ensure_loaded(:hw_kernels)), do: raise(ArgumentError, "#{said}: only on a board, with a build of circuits")
    EHLS.Memory.__at__({__MODULE__, {address, bytes}}, layout, bytes)
  end

  @doc false
  # (EHLS.MemoryPlace: before each call of a circuit)
  def storage_give(numbers, {address, bytes}), do: IO.storage_at(numbers, address, bytes)

  @doc false
  def storage_get(place, _, _), do: circuits_only!(place)

  @doc false
  def storage_set(place, _, _), do: circuits_only!(place)

  defp circuits_only!({address, _}),
    do: raise(ArgumentError, "the memory at 0x#{Integer.to_string(address, 16)} (EHLS.Nerves.Memory) is for circuits only: the CPU reaches it its owner's way")
end

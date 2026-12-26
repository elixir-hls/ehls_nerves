defmodule EHLS.Nerves.Storage do
  @moduledoc """
  Memory that is there already, under a name which circuits reach (`EHLS.Storage`): a display's, say, into which a circuit then draws by itself.

  ```elixir
  definstance show(lines, places), do: lines |> map(&pixels/1) |> chunk_every(960) |> write(places, :screen)

  :ok = EHLS.Nerves.Storage.new(:screen, 4_194_304, at: address)
  ```

  > #### The address is taken as it is {: .warning}
  >
  > Nothing can check that the memory there is the one meant. With a wrong address a circuit writes over other memory, the system's too.

  What owns the memory must keep it as long as a circuit may use it. Before it is given back, the name gets another place,
  `:ok = EHLS.Storage.new(:screen, 1)`: with `{:error, reason}`, `:busy` while a circuit draws, the circuits still have the memory. A new start of
  `EHLS.Nerves.FPGA` leaves the names with nothing, so this is called again after it.
  """
  alias EHLS.Nerves.IO

  @compile {:no_warn_undefined, :hw_kernels}

  @page 2_097_152
  @most 1_073_741_824

  @doc """
  So many bytes from the physical address `at:` on, a multiple of #{@page} (2 MiB), under a name, in place of what was there. The bytes stay as they
  are. `:ok`, or `{:error, reason}`: `:busy` while a circuit uses the name, `:too_large` for more than 1 GiB, `:not_used` where no circuit of the
  build has the name, or there is no build, `:out_of_reach` for an address the circuits' port to the memory does not have (the name then has nothing).

  One process does this for a name. For the circuits only: the CPU reaches the memory its owner's way, and `EHLS.Storage`, on the CPU, has nothing under the name.
  """
  def new(name, bytes, at: address) when is_atom(name) and is_integer(bytes) and bytes > 0 and is_integer(address) and address > 0 do
    if rem(address, @page) != 0,
      do: raise(ArgumentError, "EHLS.Nerves.Storage.new(#{inspect(name)}, #{bytes}, at: 0x#{Integer.to_string(address, 16)}): the address is no multiple of 2 MiB (0x200000)")

    case for({number, _} <- users(name), uniq: true, do: number) do
      [] ->
        {:error, :not_used}

      _ when bytes > @most ->
        {:error, :too_large}

      numbers ->
        with :ok <- IO.storage_at(numbers, address, bytes) do
          :persistent_term.erase({EHLS.Storage, name})
          :ok
        end
    end
  end

  # (none on a computer, without a build)
  defp users(name), do: if(match?({:module, _}, :code.ensure_loaded(:hw_kernels)), do: :hw_kernels.storage(name), else: [])
end

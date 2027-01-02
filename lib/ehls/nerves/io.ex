defmodule EHLS.Nerves.IO do
  @moduledoc """
  What the functions elixir-hls generates call on Nerves (`EHLS.Runtime.Nerves`): the circuits' registers, mapped into
  the BEAM's process (c_src/ehls_nerves.c). The numbers are `:hw_kernels`'.

  An application does not call these: it calls its instances (`radio(:start)`, `levels(1, 2)`), `EHLS.GPIO` and the block
  packages' functions. `EHLS.Nerves.FPGA` loads the FPGA and attaches it; before that, and after, every call raises
  `:fpga_not_loaded`.

  Any process may call, several at once: a call of several accesses (`peek/2`, `level_start/3`, ...) runs alone among such
  calls.

  A binary to or from an instance goes by DMA, without waiting: the message `{name, tag, value}` comes to the caller when
  it is over. An end takes two transfers, the one in progress and the next; one is at most #{1024 * 1024} bytes.

  A memory of circuits (`EHLS.Memory`) is in huge pages of 2 MiB, at most 1 GiB.

  Events come as messages, from `EHLS.Nerves.Events`.
  """
  @on_load :load_nif

  @doc false
  # built for the board, it does not load on the host, which a build does not need: the calls say so instead
  def load_nif do
    with {:error, reason} <- :erlang.load_nif(:filename.join(:code.priv_dir(:ehls_nerves), ~c"ehls_nerves"), 0),
         do: :persistent_term.put({__MODULE__, :not_loaded}, reason)
  end

  defp not_loaded, do: :erlang.nif_error({:nif_not_loaded, :persistent_term.get({__MODULE__, :not_loaded}, nil)})

  @doc false
  def attach(_path, _size, _csrs, _regs, _mems, _ends, _readers), do: not_loaded()
  @doc false
  def detach, do: not_loaded()
  @doc false
  def identifier(_offset), do: not_loaded()

  @doc "Starts / stops an instance: `:ok`, or `:timeout` for a start whose stop had not finished in time (started all the same)."
  def pipe_enable(_pipeline, _on), do: not_loaded()

  @doc "An instance of levels' arguments, then its start: the count of that start, or `:stopped`."
  def level_start(_level, _pipeline, _words), do: not_loaded()

  @doc "One element given to an input without DMA: `:ok`, `:full` or `:stopped`."
  def end_push(_end, _pipeline, _words), do: not_loaded()

  @doc "A stage's state words, of one moment; raises `:timeout` when they keep changing."
  def peek(_stage, _words), do: not_loaded()

  @doc "Words of a named state's memory."
  def mem_read(_stage, _addr, _count), do: not_loaded()

  @doc "A block package's register."
  def reg_read(_reg), do: not_loaded()

  @doc "Writes the low 32 bits of a value to a block package's register."
  def reg_write(_reg, _value), do: not_loaded()

  @doc "Bytes of a block package's memory (whole 32-bit words, little-endian)."
  def memory_read(_mem, _offset, _count), do: not_loaded()

  @doc "Writes whole 32-bit words to a block package's memory."
  def memory_write(_mem, _offset, _binary), do: not_loaded()

  @doc """
  Gives packed elements to an instance's input: `{name, tag, :sent}` comes once they have been read. `:busy` when the end has
  two transfers already, or when the two would leave a different number of bytes unused in their last words; `:stopped`.
  On Nerves, a word-aligned refc binary is sent directly when Linux can pin its pages and confirm they are physically contiguous;
  otherwise the input is copied to the DMA page.
  """
  def end_send(_end, _pipeline, _name, _tag, _input), do: not_loaded()

  @doc "Asks an instance's output for its next bytes: `{name, tag, binary}` comes once they are there. `:busy`, `:stopped` as `end_send/5`."
  def end_request(_end, _pipeline, _name, _tag, _bytes), do: not_loaded()

  @doc "Cancels an end's transfers: no message follows (one sent before may be in the mailbox)."
  def end_cancel(_end), do: not_loaded()

  @doc """
  The data circuits read under these names, their numbers in the build, in place of what was there: `{:ok, binary}`, the
  data in the very memory they read, or `{:error, reason}` with the old data kept: `:busy` when a circuit is reading it, `:too_large`,
  `:enomem`. The memory is given back once no name has it and no process the binary, so new data needs room beside the old. For
  data that takes more than half of the memory, first let the old go: `storage_load(names, "")`. The caller keeps
  its data when `EHLS.Nerves.FPGA` starts again.
  """
  def storage_load(names, binary), do: storage_put(names, binary)

  @doc false
  def storage_put(_names, _binary), do: not_loaded()

  @doc """
  A place of so many bytes, all 0, under these names: `{:ok, place}`, or
  `{:error, reason}` as `storage_load/2`. `storage_get/3` and `storage_set/3` are the CPU's way to its bytes: they are there as long as a circuit
  or a process has the place. The CPU's caches go by lines of 64 bytes: what it writes must not share one with what a circuit writes at that moment.
  """
  def storage_new(_names, _bytes), do: not_loaded()

  @doc """
  A place of so many bytes, all 0, under no name (`EHLS.Memory.new/2`): `{:ok, place}`, or `{:error, reason}` as `storage_new/2`. It is given back once
  no process and no name has it.
  """
  def storage_make(_bytes), do: not_loaded()

  @doc "A place under these names, in place of what they had: `:ok`, at once where they have it already, or `{:error, reason}` as `storage_new/2`."
  def storage_give(_names, _place), do: not_loaded()

  @doc "Memory from a physical address on under these names, for the circuits only (`EHLS.Nerves.Memory.at/3`): `:ok`, or `{:error, reason}`."
  def storage_at(_names, _address, _bytes), do: not_loaded()

  @doc "So many bytes of a place, from byte `at`."
  def storage_get(_place, _at, _bytes), do: not_loaded()

  @doc "The binary into a place, from byte `at`: `:ok`."
  def storage_set(_place, _at, _binary), do: not_loaded()

  @doc false
  # EHLS.Nerves.Events', first once the design is the right one, which lets the ends work: the finished transfers' messages,
  # {:ok, [{topic, word, us}]} the events, then {:select, _, _, :ready_input} to the caller at the next interrupt
  def interrupt, do: not_loaded()

  @doc false
  # A USB device's bulk endpoints for circuits' engines: `endpoints`, an IN, an OUT or both of one interface, as {address, run}.
  # The engine's register `run` (a number, as reg_read/1's) starts it when written 1, stops it when written 0, and reads 0 once it
  # has stopped: {:ok, taken, [addresses]}. usb_run/1 starts them, never reg_write: {:error, :enodev} when the endpoints have gone
  # with their device, and their memory with them. They are given back by usb_give_back/1, when the process that took them
  # ends, and before the FPGA goes. The board's package has the functions for applications.
  def usb_take(_bus, _device, _interface, _endpoints, _buffers, _buffer_size), do: not_loaded()
  @doc false
  def usb_run(_taken), do: not_loaded()
  @doc false
  def usb_give_back(_taken), do: not_loaded()

  @doc "`EHLS.Packing.pack/2`, in C."
  def pack(list, layout), do: pack(list, layout, list, [])

  defp pack(rest, layout, list, done) do
    case pack_part(rest, layout) do
      {bin, rest} -> pack(rest, layout, list, [done | bin])
      # what the NIF does not take is EHLS's to do or to refuse
      :error -> EHLS.Packing.pack(list, layout)
      bin when done == [] -> bin
      bin -> :erlang.iolist_to_binary([done | bin])
    end
  end

  @doc "`EHLS.Packing.unpack/2`, in C."
  def unpack(binary, layout) when is_binary(binary), do: unpack(binary, byte_size(binary), layout, [])

  defp unpack(_binary, 0, _layout, list), do: list

  defp unpack(binary, left, layout, list) do
    case unpack_part(binary, left, layout, list) do
      {left, list} -> unpack(binary, left, layout, list)
      :error -> EHLS.Packing.unpack(binary, layout)
    end
  end

  # (without the NIF, as on a PC when it was built for the board: EHLS's too)
  @doc false
  def pack_part(_list, _layout), do: left_to_ehls()
  @doc false
  def unpack_part(_binary, _left, _layout, _list), do: left_to_ehls()

  # :error, looked up so that the compiler does not take it for all these functions ever give
  defp left_to_ehls, do: :persistent_term.get({__MODULE__, :instead_of_the_nif}, :error)

  @doc "A topic's events as messages to a process, or no more: `EHLS.PubSub.subscribe/2`, `EHLS.Nerves.Events`."
  defdelegate event_subscribe(topic, name, bits, signed, pid, active, stamps), to: EHLS.Nerves.Events, as: :subscribe
  @doc false
  defdelegate event_unsubscribe(topic, pid), to: EHLS.Nerves.Events, as: :unsubscribe
end

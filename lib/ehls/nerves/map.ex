defmodule EHLS.Nerves.Map do
  @moduledoc """
  Where a build's registers are: `ehls_map.etf`, written by the board's build (`build/4`, `write!/2`) from LiteX's
  `csr.json` and elixir-hls' `packages.json`, read when the FPGA is loaded (`read!/1`). So the NIF is the same for every
  circuit.

  `base` and `size` are the window the registers and memories are in (the uio device's), the other addresses offsets in it.
  `ends` has the registers of each CPU end, `readers` those of what reads and writes memories (`EHLS.Memory`), `interrupt` the number of the circuits' interrupt among the SoC's (`nil`: none).
  """
  @enforce_keys [
    :base,
    :size,
    :identifier,
    :identifier_at,
    :sys_clk_hz,
    :csrs,
    :pipelines,
    :peek_stages,
    :regs,
    :mems,
    :ends,
    :readers,
    :interrupt
  ]
  defstruct @enforce_keys

  @version 5
  @none 0xFFFFFFFF
  @page 4096

  # hwstream's registers, in the order of the enum of c_src/ehls_nerves.c
  @csrs ~w(pipe_enable pipe_stopped level_sel level_word_sel level_word level_start level_issued peek_stage peek_sel
           peek_value peek_hold peek_done mem_addr mem_data mem_done push_sel push_word_sel push_word push push_room
           ev_pending ev_enable events_level events_topic events_value events_time events_now events_pop)
  # a CPU end's, in the order of its EndRegs
  @end_regs ~w(base base_high length enable finished)
  # those of what reads data by its name, in the order of its ReaderRegs
  @reader_regs ~w(page_index page size hold busy)

  @doc false
  def csrs, do: @csrs

  @doc """
  The map of a SoC: `csr` LiteX's csr.json and `packages` elixir-hls' packages.json, both decoded; `base` where the window
  starts, `sys_clk_hz` the circuits' clock (csr.json's `config_clock_frequency` is the CPU's). Raises when a register is not in the SoC (one built for other circuits).
  """
  def build(csr, packages, base, sys_clk_hz) do
    regs = csr["csr_registers"]
    at = fn name -> regs[name] && regs[name]["addr"] - base end

    numbered =
      for p <- packages, r <- p["registers"] || [] do
        name = "#{p["gateware"]}_#{r["name"]}"

        {r["index"],
         at.(name) || raise(ArgumentError, "ehls_map: the SoC has no register #{name}: built for other circuits?")}
      end

    mems =
      for p <- packages, m <- p["memories"] || [] do
        window =
          csr["memories"]["#{p["gateware"]}_mem"] ||
            raise(ArgumentError, "ehls_map: the SoC has no memory #{p["gateware"]}_mem: built for other circuits?")

        if window["base"] < base,
          do:
            raise(
              ArgumentError,
              "ehls_map: #{p["gateware"]}_mem at 0x#{Integer.to_string(window["base"], 16)}: before the window"
            )

        {m["index"], {window["base"] + m["offset"] - base, m["bytes"], m["mode"] == "w"}}
      end
      |> in_order!()

    %__MODULE__{
      base: base,
      size: window_size(csr, mems, base),
      identifier: csr["constants"]["config_identifier"],
      identifier_at: csr["csr_bases"]["identifier_mem"] - base,
      sys_clk_hz: sys_clk_hz,
      csrs: Enum.map(@csrs, &at.("hwstream_#{&1}")),
      pipelines: csr["constants"]["hwstream_pipelines"] || 0,
      peek_stages: csr["constants"]["hwstream_peek_stages"] || 0,
      regs: in_order!(numbered),
      mems: mems,
      ends: numbered(at, "end", @end_regs),
      readers: numbered(at, "read", @reader_regs),
      interrupt: csr["constants"]["hwstream_interrupt"]
    }
  end

  # hwstream_end0_base, ... as many as there are
  defp numbered(at, what, [first | _] = regs) do
    Stream.from_index()
    |> Stream.take_while(&at.("hwstream_#{what}#{&1}_#{first}"))
    |> Enum.map(fn n ->
      for r <- regs do
        name = "hwstream_#{what}#{n}_#{r}"
        at.(name) || raise(ArgumentError, "ehls_map: the SoC has no register #{name}: no DMA to the memory of Linux?")
      end
    end)
  end

  # up to the end of the last register block (LiteX gives each at most 4 KiB) or package memory, in whole pages; csr.json's
  # other memories are the processor's own
  defp window_size(csr, mems, base) do
    ends = for({_, b} <- csr["csr_bases"], do: b - base + @page) ++ for {at, bytes, _} <- mems, do: at + bytes
    div(Enum.max(ends) + @page - 1, @page) * @page
  end

  # the numbers are the index: 0, 1, 2, ... without a gap
  defp in_order!(numbered) do
    sorted = Enum.sort_by(numbered, &elem(&1, 0))

    if Enum.map(sorted, &elem(&1, 0)) != Enum.to_list(0..(length(sorted) - 1)//1),
      do: raise(ArgumentError, "ehls_map: the numbers of packages.json are not 0, 1, 2, ...: #{inspect(sorted)}")

    Enum.map(sorted, &elem(&1, 1))
  end

  def write!(%__MODULE__{} = map, path),
    do: File.write!(path, :erlang.term_to_binary({:ehls_map, @version, Map.from_struct(map)}))

  def read!(path) do
    case :erlang.binary_to_term(File.read!(path)) do
      {:ehls_map, @version, fields} -> struct!(__MODULE__, fields)
      other -> raise ArgumentError, "#{path}: not a map of this version of ehls_nerves (#{inspect(other, limit: 3)})"
    end
  end

  @doc false
  # what EHLS.Nerves.IO.attach/7 takes after the device's path
  def attach_args(%__MODULE__{} = m) do
    csrs =
      for o <- Enum.map(m.csrs, &(&1 || @none)) ++ [m.pipelines, m.peek_stages, m.sys_clk_hz, m.base],
          into: <<>>,
          do: <<o::native-32>>

    regs = for o <- m.regs, into: <<>>, do: <<o::native-32>>

    mems =
      for {o, bytes, w} <- m.mems, into: <<>>, do: <<o::native-32, bytes::native-32, if(w, do: 1, else: 0)::native-32>>

    ends = for o <- List.flatten(m.ends), into: <<>>, do: <<o::native-32>>
    readers = for o <- List.flatten(m.readers), into: <<>>, do: <<o::native-32>>
    [m.size, csrs, regs, mems, ends, readers]
  end
end

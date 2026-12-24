defmodule EHLS.Nerves.MapTest do
  use ExUnit.Case, async: true
  alias EHLS.Nerves.Map

  @base 0xA0000000
  @csr %{
    "csr_bases" => %{"ctrl" => @base, "identifier_mem" => @base + 0x800, "hwstream" => @base + 0x1000},
    "csr_registers" => %{
      "hwstream_pipe_enable" => %{"addr" => @base + 0x1000},
      "hwstream_peek_value" => %{"addr" => @base + 0x1010},
      "leds_on" => %{"addr" => @base + 0x1800},
      "leds_off" => %{"addr" => @base + 0x1804}
    },
    "constants" => %{
      "config_identifier" => "x",
      "config_clock_frequency" => 1_333_333_008,
      "hwstream_pipelines" => 2,
      "hwstream_peek_stages" => 3
    },
    "memories" => %{
      "sram" => %{"base" => 0, "size" => 8192},
      "qspi" => %{"base" => 0xC0000000, "size" => 0x4000000},
      "leds_mem" => %{"base" => @base + 0x20000, "size" => 0x1800}
    }
  }
  @packages [
    %{
      "gateware" => "leds",
      "registers" => [%{"name" => "off", "index" => 1}, %{"name" => "on", "index" => 0}],
      "memories" => [%{"name" => "m", "index" => 0, "offset" => 0x1000, "bytes" => 2048, "mode" => "w"}]
    }
  ]

  test "offsets in the window, in the numbers' order" do
    m = Map.build(@csr, @packages, @base, 100_000_000)
    assert m.regs == [0x1800, 0x1804]
    assert m.mems == [{0x21000, 2048, true}]
    assert m.size == 0x22000

    assert Enum.zip(Map.csrs(), m.csrs) |> Enum.filter(&elem(&1, 1)) == [
             {"pipe_enable", 0x1000},
             {"peek_value", 0x1010}
           ]

    assert {m.pipelines, m.peek_stages, m.identifier_at, m.sys_clk_hz} == {2, 3, 0x800, 100_000_000}
    assert {m.ends, m.readers, m.interrupt} == {[], [], nil}
  end

  test "the CPU ends' registers, as many ends as there are, and the interrupt" do
    regs =
      for e <- 0..1, {r, i} <- Enum.with_index(~w(base length enable done base_high finished)), into: %{} do
        {"hwstream_end#{e}_#{r}", %{"addr" => @base + 0x1100 + 0x20 * e + 4 * i}}
      end

    csr =
      update_in(@csr["csr_registers"], &Elixir.Map.merge(&1, regs)) |> put_in(["constants", "hwstream_interrupt"], 1)

    m = Map.build(csr, @packages, @base, 100_000_000)
    # base, base_high, length, enable, finished
    assert m.ends == [[0x1100, 0x1110, 0x1104, 0x1108, 0x1114], [0x1120, 0x1130, 0x1124, 0x1128, 0x1134]]
    assert m.interrupt == 1

    csr = update_in(csr["csr_registers"], &Elixir.Map.delete(&1, "hwstream_end1_base_high"))

    assert_raise ArgumentError, ~r/no register hwstream_end1_base_high/, fn ->
      Map.build(csr, @packages, @base, 100_000_000)
    end
  end

  test "the registers of what reads data by its name" do
    regs =
      for {r, i} <- Enum.with_index(~w(page_index page size hold busy missed)), into: %{} do
        {"hwstream_read0_#{r}", %{"addr" => @base + 0x1200 + 4 * i}}
      end

    csr = update_in(@csr["csr_registers"], &Elixir.Map.merge(&1, regs))
    assert Map.build(csr, @packages, @base, 100_000_000).readers == [[0x1200, 0x1204, 0x1208, 0x120C, 0x1210]]
  end

  test "a SoC of other circuits is refused" do
    assert_raise ArgumentError, ~r/no register leds_o/, fn ->
      Map.build(put_in(@csr["csr_registers"], %{}), @packages, @base, 100_000_000)
    end

    assert_raise ArgumentError, ~r/no memory leds_mem/, fn ->
      Map.build(put_in(@csr["memories"], %{}), @packages, @base, 100_000_000)
    end
  end

  test "a memory the window does not reach is refused" do
    csr = put_in(@csr["memories"]["leds_mem"]["base"], 0x80000000)
    assert_raise ArgumentError, ~r/leds_mem at 0x80000000/, fn -> Map.build(csr, @packages, @base, 100_000_000) end
  end

  @tag :tmp_dir
  test "written and read back", %{tmp_dir: dir} do
    m = Map.build(@csr, @packages, @base, 100_000_000)
    path = Path.join(dir, "ehls_map.etf")
    Map.write!(m, path)
    assert Map.read!(path) == m
    File.write!(path, :erlang.term_to_binary({:ehls_map, 0, %{}}))
    assert_raise ArgumentError, ~r/not a map of this version/, fn -> Map.read!(path) end
  end
end

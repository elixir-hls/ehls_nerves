defmodule EHLS.Nerves.PackTest do
  use ExUnit.Case, async: true
  alias EHLS.Nerves.IO, as: NIF
  alias EHLS.Packing

  defp values(l) when is_integer(l) do
    n = abs(l)
    top = Integer.pow(2, n)
    # inside the type, its ends, and outside of it
    Enum.random([0, 1, -1, top - 1, top, div(top, 2), div(top, 2) - 1, -div(top, 2), -div(top, 2) - 1, :rand.uniform(top) - 1, -:rand.uniform(top)])
  end

  defp values(l), do: l |> Tuple.to_list() |> Enum.map(&values/1) |> List.to_tuple()

  test "as EHLS does, for every width, tuples in tuples, lists of any length" do
    layouts = Enum.flat_map(1..64, &[&1, -&1]) ++ [{8, -16}, {4, {{32, 32}, {32, 32}}, {-32, -17, 1}}, {7}, Tuple.duplicate(-16, 40), {{{-3}}, 64}]

    for l <- layouts, n <- [0, 1, 2, 37] do
      xs = for _ <- 1..n//1, do: values(l)
      bin = Packing.pack(xs, l)
      assert NIF.pack(xs, l) == bin
      assert NIF.unpack(bin, l) == Packing.unpack(bin, l)
    end

    # more than one part, and at the ends of one
    for {l, n} <- [{-16, 16_384}, {-16, 16_385}, {-16, 16_386}, {{8, -16}, 50_000}, {64, 4097}] do
      xs = for _ <- 1..n, do: if(l == 64, do: :rand.uniform(Integer.pow(2, 64)) - 1, else: values(l))
      assert {_, [_ | _]} = NIF.pack_part(xs ++ xs, l)
      bin = Packing.pack(xs, l)
      assert NIF.pack(xs, l) == bin
      assert NIF.unpack(bin, l) == Packing.unpack(bin, l)
    end
  end

  test "by the NIF" do
    assert NIF.pack_part([1, 2], 16) == <<1, 0, 2, 0>>
    assert NIF.unpack_part(<<1, 0, 2, 0>>, 4, 16, [3]) == {0, [1, 2, 3]}
  end

  test "what EHLS takes and the NIF does not; what both refuse" do
    assert NIF.pack([Integer.pow(2, 70) + 5], 16) == <<5, 0>>
    assert NIF.pack([], {}) == Packing.pack([], {})

    for {xs, l} <- [{[1, :a], 8}, {[{1, 2}], {8, 8, 8}}, {[1 | 2], 8}, {[1.5], 8}, {[1], {8}}, {:a, 8}] do
      wanted = kind(fn -> Packing.pack(xs, l) end)
      assert is_atom(wanted) and kind(fn -> NIF.pack(xs, l) end) == wanted
    end

    for {b, l} <- [{<<1, 2, 3>>, 16}, {:a, 8}], do: assert(kind(fn -> NIF.unpack(b, l) end) == kind(fn -> Packing.unpack(b, l) end))
  end

  test "without the NIF: as EHLS" do
    # the module by another name: the NIF does not load into it
    [{mod, _}] =
      "lib/ehls/nerves/io.ex" |> File.read!() |> String.replace("defmodule EHLS.Nerves.IO do", "defmodule EHLS.Nerves.PackTest.NoNIF do") |> Code.compile_string()

    assert mod.pack_part([1], 16) == :error
    assert mod.pack([{1, -2}, {300, 70000}], {8, -16}) == Packing.pack([{1, -2}, {300, 70000}], {8, -16})
    assert mod.unpack(<<1, 254, 255, 44, 112, 17>>, {8, -16}) == [{1, -2}, {44, 4464}]
  end

  defp kind(fun) do
    fun.()
  rescue
    e -> e.__struct__
  end
end

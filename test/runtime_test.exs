defmodule EHLS.Runtime.NervesTest do
  use ExUnit.Case, async: true

  test "too many CPU ends are said before the build, and whose they are" do
    p = fn name, n -> %{"module" => "M", "name" => name, "ends" => for(i <- 1..n//1, do: %{"index" => i})} end
    assert EHLS.Runtime.Nerves.ends!([p.("a", 20), p.("b", 11), %{"module" => "M", "name" => "none"}]) == :ok
    e = assert_raise Mix.Error, fn -> EHLS.Runtime.Nerves.ends!([p.("a", 12), p.("b", 20)]) end
    assert e.message =~ "32 CPU ends" and e.message =~ "M.b: 20, M.a: 12"
  end
end

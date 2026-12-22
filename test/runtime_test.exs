defmodule EHLS.Runtime.NervesTest do
  use ExUnit.Case, async: true
  @moduletag :tmp_dir

  defp hw(dir, files) do
    File.mkdir_p!(Path.join(dir, "hw"))
    for {f, v} <- files, do: File.write!(Path.join([dir, "hw", f]), JSON.encode!(v))
  end

  test "events stop the build, naming them", %{tmp_dir: dir} do
    hw(dir, %{"pipelines.json" => [], "topics.json" => [%{"name" => "door"}]})
    assert_raise RuntimeError, ~r/events are not there yet: door/, fn -> EHLS.Runtime.Nerves.generate(dir) end
  end
end

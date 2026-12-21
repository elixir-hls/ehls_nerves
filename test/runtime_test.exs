defmodule EHLS.Runtime.NervesTest do
  use ExUnit.Case, async: true
  @moduletag :tmp_dir

  defp hw(dir, files) do
    File.mkdir_p!(Path.join(dir, "hw"))
    for {f, v} <- files, do: File.write!(Path.join([dir, "hw", f]), JSON.encode!(v))
  end

  test "an output by DMA and events stop the build, naming them", %{tmp_dir: dir} do
    hw(dir, %{
      "pipelines.json" => [%{"module" => "R", "name" => "radio", "ends" => [%{"dir" => "in"}, %{"dir" => "out"}]}]
    })

    assert_raise RuntimeError, ~r/needs DMA.*R\.radio/, fn -> EHLS.Runtime.Nerves.generate(dir) end
    hw(dir, %{"pipelines.json" => [], "topics.json" => [%{"name" => "door"}]})
    assert_raise RuntimeError, ~r/events need interrupts.*door/, fn -> EHLS.Runtime.Nerves.generate(dir) end
  end
end

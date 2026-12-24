defmodule EHLS.Runtime.Nerves do
  @moduledoc """
  elixir-hls' runtime backend for Nerves: the generated functions call `EHLS.Nerves.IO`, which reaches the LiteX SoC's
  registers through Linux. The board's package names it (`c:EHLS.Target.backends/0`).
  """
  @behaviour EHLS.Runtime

  @impl true
  def name, do: :nerves

  @impl true
  def module, do: EHLS.Nerves.IO

  @impl true
  def socs, do: [:litex]

  @impl true
  def storage?, do: true

  @impl true
  def generate(out) do
    out |> Path.join("hw/pipelines.json") |> pipelines() |> ends!()
    EHLS.Runtime.write_indices(out, module())
  end

  defp pipelines(path), do: if(File.exists?(path), do: path |> File.read!() |> :json.decode(), else: [])

  @most_ends 31

  @doc """
  Raises where the instances have more CPU ends than the circuits' interrupt has bits for, #{@most_ends}: before the build, not when a board
  loads the circuits. `pipelines`: the build's `hw/pipelines.json`.
  """
  def ends!(pipelines) do
    counts = for p <- pipelines, n = length(p["ends"] || []), n > 0, do: {"#{p["module"]}.#{p["name"]}", n}
    all = counts |> Enum.map(&elem(&1, 1)) |> Enum.sum()

    if all > @most_ends do
      Mix.raise(
        "#{all} CPU ends, and the circuits' interrupt has room for #{@most_ends}: each argument and each output of an instance is one. Arguments with " <>
          "a value for each call can be one, a tuple. " <> Enum.map_join(Enum.sort_by(counts, &(-elem(&1, 1))), ", ", fn {name, n} -> "#{name}: #{n}" end)
      )
    end

    :ok
  end
end

defmodule EHLS.Runtime.Nerves do
  @moduledoc """
  elixir-hls' runtime backend for Nerves: the generated functions call `EHLS.Nerves.IO`, which reaches the LiteX SoC's
  registers through Linux. Chosen by the board's package (`EHLS_RUNTIME=EHLS.Runtime.Nerves` in its build) and, for the
  application's own compile, by

      config :elixir_hls, soc: EHLS.SoC.LiteX, runtime: EHLS.Runtime.Nerves

  What needs DMA or interrupts stops the build: an instance's output to the CPU, and events.
  """
  @behaviour EHLS.Runtime

  @impl true
  def name, do: :nerves

  @impl true
  def module, do: EHLS.Nerves.IO

  @impl true
  def socs, do: [:litex]

  @impl true
  def generate(out) do
    supported!(Path.join(out, "hw"))
    EHLS.Runtime.write_indices(out, module())
  end

  defp supported!(hw) do
    outputs =
      for p <- json(hw, "pipelines.json"), e <- p["ends"] || [], e["dir"] == "out", do: "#{p["module"]}.#{p["name"]}"

    topics = for t <- json(hw, "topics.json"), do: t["name"]

    if outputs != [],
      do:
        raise(
          "ehls_nerves: an instance's output to the CPU needs DMA, which is not there yet: #{Enum.join(outputs, ", ")}"
        )

    if topics != [],
      do: raise("ehls_nerves: events need interrupts, which are not there yet: #{Enum.join(topics, ", ")}")
  end

  defp json(hw, name) do
    path = Path.join(hw, name)
    if File.exists?(path), do: path |> File.read!() |> JSON.decode!(), else: []
  end
end

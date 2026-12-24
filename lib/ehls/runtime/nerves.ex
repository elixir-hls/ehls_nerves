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
  def generate(out), do: EHLS.Runtime.write_indices(out, module())
end

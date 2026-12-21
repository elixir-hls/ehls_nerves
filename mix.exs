defmodule EHLSNerves.MixProject do
  use Mix.Project

  def project do
    [
      app: :ehls_nerves,
      version: "0.1.0-dev",
      elixir: "~> 1.18",
      compilers: [:elixir_make | Mix.compilers()],
      make_targets: ["all"],
      make_clean: ["clean"],
      make_env: fn -> if Mix.env() == :test, do: %{"EHLS_NERVES_MODEL" => "1"}, else: %{} end,
      deps: deps(),
      description: "Elixir HLS's runtime for Nerves: circuits in the FPGA of a Linux SoC, from the BEAM",
      package: [
        licenses: ["Apache-2.0"],
        links: %{"GitHub" => "https://github.com/elixir-hls/ehls_nerves"},
        files: ~w(lib c_src Makefile mix.exs README.md LICENSE)
      ]
    ]
  end

  def application, do: [extra_applications: [:logger]]

  defp deps do
    [
      # EHLS.Runtime.write_indices/2 (elixir-hls-dev#264) is not in a release yet; ELIXIR_HLS: a working copy
      if(path = System.get_env("ELIXIR_HLS"),
        do: {:elixir_hls, path: path},
        else: {:elixir_hls, git: "https://github.com/elixir-hls/elixir-hls-dev.git", branch: "main"}
      ),
      {:elixir_make, "~> 0.9", runtime: false}
    ]
  end
end

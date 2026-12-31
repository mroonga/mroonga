require "English"
require "json"
require "open-uri"
require "pathname"
require "rexml"
require "zlib"

groonga_repository = ENV["GROONGA_REPOSITORY"]
if groonga_repository.nil?
  raise "Specify GROONGA_REPOSITORY environment variable"
end
require "#{groonga_repository}/packages/packages-groonga-org-package-task"

class MroongaPackageTask < PackagesGroongaOrgPackageTask
  def initialize(package_name)
    super(package_name, detect_version, detect_release_time)
    if package_name.end_with?("-mroonga")
      @mysql_package = package_name.gsub(/-mroonga\z/, "")
    else
      @mysql_package = nil
    end
    @original_archive_base_name = "mroonga-#{@version}"
    @original_archive_name = "#{@original_archive_base_name}.tar.gz"
  end

  private
  def top_directory
    packages_directory.parent
  end

  def packages_directory
    Pathname(__dir__)
  end

  def package_directory
    packages_directory + @package
  end

  def detect_version
    ENV["VERSION"] || (top_directory + "version_full").read.chomp
  end

  def detect_mysql_version(distribution, code_name)
    __send__("detect_mysql_version_#{distribution}", code_name)
  end

  def detect_rpm_version(base_url, name)
    repomd_url = base_url + "repodata/repomd.xml"
    repomd_doc = URI.open(repomd_url) do |repomd|
      REXML::Document.new(repomd)
    end
    primary_xml_gz_href = repomd_doc.elements["/repomd/data[@type='primary']/location"]["href"]
    primary_doc = URI.open(base_url + primary_xml_gz_href) do |primary_xml_gz|
      Zlib::GzipReader.wrap(primary_xml_gz) do |reader|
        REXML::Document.new(reader.read)
      end
    end
    versions = primary_doc.elements.to_a("metadata/package[name='#{name}']/version").map do |version|
      ver = version["ver"]
      # "1.el9" -> "1"
      rel_without_dist = version["rel"].split(".").first
      "#{ver}-#{rel_without_dist}"
    end
    versions.sort_by {|version| Gem::Version.new(version)}.last
  end

  def detect_mysql_version_oracle(distribution, code_name)
    repository_name = @mysql_package.gsub(/-community/, "")
    unless repository_name == "mysql-8.0"
      repository_name += "-lts"
    end
    sources_gz_url =
      "https://repo.mysql.com/apt/#{distribution}/dists/#{code_name}/" +
      "#{repository_name}/source/Sources.gz"
    URI.open(sources_gz_url) do |response|
      reader = Zlib::GzipReader.new(response)
      sources = reader.read
      sources.each_line do |line|
        case line.chomp
        when /\AVersion: /
          return $POSTMATCH
        end
      end
      message = "No version information: "
      message << "<#{@mysql_package}>: <#{distribution}>/<#{code_name}>:\n"
      message << sources
      raise message
    end
  end

  def detect_debian_source_package_version(sources_xz_url,
                                           source_package_name)
    version = nil
    begin
      URI.open(sources_xz_url, "rb") do |sources_xz|
        IO.pipe do |input_read, input_write|
          IO.pipe do |output_read, output_write|
            pid = spawn("xz", "--decompress", "--stdout",
                        in: input_read,
                        out: output_write)
            input_read.close
            output_write.close
            # We need to write and read concurrently. If we read after
            # we write all data, xz may be blocked by writing to the
            # full pipe and we may be blocked by writing to xz.
            writer = Thread.new do
              begin
                IO.copy_stream(sources_xz, input_write)
              rescue Errno::EPIPE
                # xz is failed. We check the exit status of xz later.
              ensure
                input_write.close
              end
            end
            output_read.set_encoding("UTF-8")
            package = nil
            output_read.each_line(chomp: true) do |line|
              case line
              when ""
                package = nil
              when /\APackage: /
                package = $POSTMATCH
              when /\AVersion: /
                next unless package == source_package_name
                version ||= $POSTMATCH
              end
            end
            writer.join
            _, status = Process.waitpid2(pid)
            unless status.success?
              raise "Failed to decompress: <#{sources_xz_url}>"
            end
          end
        end
      end
    rescue OpenURI::HTTPError => error
      return nil if error.io.status[0] == "404"
      raise
    end
    version
  end

  def detect_mysql_version_debian_debian(code_name)
    source_package_name = @mysql_package
    if @mysql_package.start_with?("mariadb-")
      source_package_name = "mariadb"
    end
    # We don't use sources.debian.org because it doesn't include
    # versions in the security archive. We need the version that apt
    # installs. It may be in "#{code_name}-updates" or
    # "#{code_name}-security".
    #
    # Versions in "#{code_name}-security" and "#{code_name}-updates"
    # are always newer than "#{code_name}". So we use the first found
    # version in "#{code_name}-security", "#{code_name}-updates" and
    # "#{code_name}". MySQL/MariaDB have never been in both of
    # "#{code_name}-security" and "#{code_name}-updates". So we don't
    # compare versions in them.
    sources_xz_urls = [
      "https://security.debian.org/debian-security/" +
      "dists/#{code_name}-security/main/source/Sources.xz",
      "https://deb.debian.org/debian/dists/#{code_name}-updates/" +
      "main/source/Sources.xz",
      "https://deb.debian.org/debian/dists/#{code_name}/" +
      "main/source/Sources.xz",
    ]
    sources_xz_urls.each do |sources_xz_url|
      version = detect_debian_source_package_version(sources_xz_url,
                                                     source_package_name)
      return version if version
    end
    message = "No version information: "
    message << "<#{@mysql_package}>: <#{code_name}>: "
    message << sources_xz_urls.inspect
    raise message
  end

  def detect_mysql_version_debian(code_name)
    if @mysql_package.start_with?("mysql-community-")
      detect_mysql_version_oracle("debian", code_name)
    else
      detect_mysql_version_debian_debian(code_name)
    end
  end

  def detect_ubuntu_package_version(code_name, package_name)
    @ubuntu_package_versions ||= {}
    cache_key = [code_name, package_name]
    version = @ubuntu_package_versions[cache_key]
    return version if version
    # "mariadb-10.5" -> "mariadb-server-10.5"
    # "mysql-5.7" -> "mysql-server-5.7"
    ubuntu_package_name = package_name.sub(/-/, "-server-")
    # "mariadb" -> "mariadb-server"
    # "mysql" -> "mysql-server"
    ubuntu_package_name += "-server" unless ubuntu_package_name.include?("-")
    case code_name
    when "jammy"
    else
      # "mariadb-server-10.11" -> "mariadb-server"
      # New Ubuntu don't include version number in package name.
      ubuntu_package_name = ubuntu_package_name.gsub(/-[\d.]+\z/, "")
    end
    # Use the Launchpad API instead of packages.ubuntu.com because
    # packages.ubuntu.com may not be updated yet and may return
    # an old version that is already replaced in the archive.
    launchpad_api_base_url = "https://api.launchpad.net/1.0"
    query_parameters = {
      "ws.op" => "getPublishedBinaries",
      "binary_name" => ubuntu_package_name,
      "exact_match" => "true",
      "status" => "Published",
      "order_by_date" => "true",
      "distro_arch_series" =>
        "#{launchpad_api_base_url}/ubuntu/#{code_name}/amd64",
    }
    query = URI.encode_www_form(query_parameters)
    published_binaries_url =
      "#{launchpad_api_base_url}/ubuntu/+archive/primary?#{query}"
    max_n_retries = 2
    begin
      published_binaries =
        URI.open(published_binaries_url) do |published_binaries_response|
          JSON.parse(published_binaries_response.read)
        end
    rescue OpenURI::HTTPError => error
      raise if error.io.status[0] != "500"
      max_n_retries -= 1
      raise if max_n_retries.negative?
      retry
    end
    # We don't use the "proposed" and "backports" pockets because apt
    # doesn't install packages in them by default.
    available_pockets = ["Release", "Security", "Updates"]
    entries = published_binaries["entries"].select do |entry|
      available_pockets.include?(entry["pocket"])
    end
    if entries.empty?
      raise "No version information: <#{package_name}>: <#{code_name}>"
    end
    # "order_by_date=true" returns the newest published entry first.
    # The newest published version is the version that apt installs.
    version = entries[0]["binary_package_version"]
    @ubuntu_package_versions[cache_key] = version
    version
  end

  def detect_mysql_version_ubuntu(code_name)
    if @mysql_package.start_with?("mysql-community-")
      detect_mysql_version_oracle("ubuntu", code_name)
    else
      detect_ubuntu_package_version(code_name, @mysql_package)
    end
  end

  def docker_build_options(os, architecture)
    options = super
    return options unless @mysql_package&.start_with?("mysql-community-")
    distribution, code_name = os.split("-", 2)
    case distribution
    when "debian", "ubuntu"
      # The Docker image for mysql-community-* includes the MySQL
      # source and libmysqlclient-dev. We need to rebuild the image
      # when a new MySQL is released. Docker invalidates the cache
      # when a value of "ARG" is changed.
      mysql_version = detect_mysql_version(distribution, code_name)
      options += ["--build-arg", "MYSQL_VERSION=#{mysql_version}"]
    end
    options
  end

  def detect_required_groonga_version
    (top_directory + "required_groonga_version").read.chomp
  end

  def original_archive_path
    top_directory + @original_archive_name
  end

  def define_archive_task
    file original_archive_path.to_s do
      source_archive_url = built_package_url(:source, @original_archive_name)
      download(source_archive_url, original_archive_path.to_s)
    end

    [@archive_name, deb_archive_name, rpm_archive_name].each do |archive_name|
      file archive_name => original_archive_path.to_s do
        sh("tar", "xf", original_archive_path.to_s)
        archive_base_name = File.basename(archive_name, ".tar.gz")
        if @original_archive_base_name != archive_base_name
          mv(@original_archive_base_name, archive_base_name)
        end
        sh("tar", "czf", archive_name, archive_base_name)
        rm_r(archive_base_name)
      end
    end
  end

  def debian_remove_versionless_control_entry?(distribution, code_name)
    return false unless distribution == "ubuntu"
    return false if @mysql_package.start_with?("mysql-community-")
    versionless_mysql_package = @mysql_package.gsub(/\-[\d.]+\z/, "")
    detect_ubuntu_package_version(code_name, @mysql_package) !=
      detect_ubuntu_package_version(code_name, versionless_mysql_package)
  end

  def apt_prepare_debian_control(control_in, target)
    distribution, code_name, architecture = target.split("-", 3)
    control =
      control_in
        .gsub(/@REQUIRED_GROONGA_VERSION@/,
              detect_required_groonga_version)
        .gsub(/@MYSQL_VERSION@/,
              detect_mysql_version(distribution, code_name))
    if debian_remove_versionless_control_entry?(distribution, code_name)
      in_mysql_server_mroonga = false
      replaced_control = ""
      control.each_line do |line|
        case line.chomp
        when ""
          if in_mysql_server_mroonga
            in_mysql_server_mroonga = false
          else
            replaced_control.print(line)
          end
        when "Package: mysql-server-mroonga"
          in_mysql_server_mroonga = true
        else
          next if in_mysql_server_mroonga
          replaced_control.print(line)
        end
      end
      control = replaced_control
    end
    control
  end

  def rpm_archive_name
    @original_archive_name
  end

  def detect_mariadb_rpm_version
    series = @mysql_package.split("-", 2)[1]
    base_url = "https://yum.mariadb.org/#{series}/rhel/9/x86_64/"
    detect_rpm_version(base_url, "MariaDB")
  end

  def mariadb_rpm_version
    @mariadb_rpm_version ||= detect_mariadb_rpm_version
  end

  def detect_mariadb_release_yum
    mariadb_rpm_version.split("-")[1]
  end

  def detect_mariadb_version_yum
    mariadb_rpm_version.split("-")[0]
  end

  def split_mysql_package
    *names, series = @mysql_package.split("-")
    [names.join("-"), series]
  end

  def detect_mysql_community_rpm_version(minimal: false)
    name = split_mysql_package[0]
    series = split_mysql_package[1]
    base_url = "https://repo.mysql.com/yum/mysql-#{series}-community/#{minimal ? "docker/" : ""}el/9/SRPMS/"
    detect_rpm_version(base_url, name)
  end

  def mysql_community_rpm_version
    @mysql_community_rpm_version ||= detect_mysql_community_rpm_version
  end

  def mysql_community_minimal_rpm_version
    @mysql_community_minimal_rpm_version ||=
      detect_mysql_community_rpm_version(minimal: true)
  end

  def detect_percona_server_rpm_version
    series = split_mysql_package[1]
    short_series = series.gsub(".", "")
    if short_series == "84"
      short_series = "84-lts"
    end
    srpms_url =
      "https://repo.percona.com/ps-#{short_series}/yum/release/9/SRPMS"
    index_html = URI.open(srpms_url) do |response|
      response.read
    end
    index_html.
      scan(/href="(.+?)"/i).
      flatten.
      filter_map {|href| href[/\Apercona-server-(\d+\.\d+\.\d+-\d+\.\d+)/, 1]}.
      max_by {|version| Gem::Version.new(version)}
  end

  def percona_server_rpm_version
    @percona_server_rpm_version ||= detect_percona_server_rpm_version
  end

  def detect_mysql_release_yum
    name, series = split_mysql_package
    case name
    when "mysql-community"
      mysql_community_rpm_version.split("-")[1]
    when "mysql-community-minimal"
      mysql_community_minimal_rpm_version.split("-")[1]
    end
  end

  def detect_mysql_version_yum
    name, series = split_mysql_package
    case name
    when "mysql-community"
      mysql_community_rpm_version.split("-")[0]
    when "mysql-community-minimal"
      mysql_community_minimal_rpm_version.split("-")[0]
    when "percona-server"
      percona_server_rpm_version.split("-")[0]
    end
  end

  def detect_percona_server_release_yum
    percona_server_rpm_version[/\.(\d+)\z/, 1]
  end

  def detect_percona_server_version_yum
    percona_server_rpm_version[/-(\d+)\.\d+\z/, 1]
  end

  def yum_expand_variable(key)
    case key
    when "MARIADB_RELEASE"
      detect_mariadb_release_yum
    when "MARIADB_VERSION"
      detect_mariadb_version_yum
    when "MYSQL_RELEASE"
      detect_mysql_release_yum
    when "MYSQL_VERSION"
      detect_mysql_version_yum
    when "PERCONA_SERVER_RELEASE"
      detect_percona_server_release_yum
    when "PERCONA_SERVER_VERSION"
      detect_percona_server_version_yum
    when "REQUIRED_GROONGA_VERSION"
      detect_required_groonga_version
    else
      super
    end
  end

  def enable_windows?
    false
  end

  def use_built_package?
    true
  end

  def built_package_url(target_namespace, target)
    url = "https://github.com/mroonga/mroonga/releases/download/v#{@version}/"
    if target_namespace == :source
      url << target
    else
      url << "#{@package}-#{target}.tar.gz"
    end
    url
  end

  def built_package_n_split_components
    1
  end

  def github_repository
    "mroonga/mroonga"
  end

  def github_actions_workflow_file_name(target_namespace, target)
    case target_namespace
    when :apt, :yum
      "linux.yml"
    when :windows
      "windows.yml"
    else
      super
    end
  end

  def github_actions_artifact_name(target_namespace, target)
    case target_namespace
    when :apt, :yum
      "packages-#{@mysql_package}-#{target}"
    else
      raise NotImplementedError
    end
  end

  def tag_name
    "v#{@version}"
  end
end

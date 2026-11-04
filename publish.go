package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

const (
	repo_root                  = "/home/lecaseus/selfhosted/www"
	posts_dir                  = repo_root + "/content/posts"
	notes_content_dir          = repo_root + "/content/notes"
	site_base_url              = "https://cheztervargas.com"
	default_editor             = "hx"
	default_level              = "note"
	frontmatter_date_layout    = "2006-01-02T15:04:05-07:00"
	webmention_request_timeout = 15 * time.Second
	max_discovery_body_bytes   = 1 << 20
)

// each level needs a matching .entry-row .lvl[data-lvl="..."] rule in styles.css
var allowed_levels = []string{"info", "warn", "note"}

// each kind needs a matching entry under params.note_kinds in hugo.toml
var allowed_kinds = []string{"reply", "like", "bookmark", "quote"}

var err_usage = errors.New("usage")

var (
	non_alphanumeric_or_space = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace_run            = regexp.MustCompile(`\s+`)
	dash_run                  = regexp.MustCompile(`-+`)
	webmention_link_header    = regexp.MustCompile(`<([^>]+)>;\s*rel="?webmention"?`)
	webmention_link_tag       = regexp.MustCompile(`<link[^>]+rel=["']webmention["'][^>]+href=["']([^"']+)["']|<link[^>]+href=["']([^"']+)["'][^>]+rel=["']webmention["']`)
)

var (
	standard_input = bufio.NewScanner(os.Stdin)
	http_client    = &http.Client{Timeout: webmention_request_timeout}
)

func main() {
	err := run_command(os.Args[1:])
	if err == nil {
		return
	}
	if errors.Is(err, err_usage) {
		print_usage()
		os.Exit(1)
	}
	fmt.Fprintln(os.Stderr, "error:", err)
	os.Exit(1)
}

func run_command(args []string) error {
	if len(args) == 0 {
		return err_usage
	}

	switch args[0] {
	case "blog":
		if len(args) != 2 {
			return err_usage
		}
		return run_post(args[1])
	case "note":
		return run_note()
	default:
		return err_usage
	}
}

func print_usage() {
	fmt.Fprintln(os.Stderr, "usage:")
	fmt.Fprintln(os.Stderr, "  publish blog <path-to-md-file-in-posts-dir>")
	fmt.Fprintln(os.Stderr, "  publish note")
}

func run_note() error {
	body, err := compose_in_editor("cv-note-*.md")
	if err != nil {
		return err
	}
	body = strings.TrimSpace(body)
	if body == "" {
		return errors.New("note body can't be empty")
	}

	level := pick_level()
	tags := split_tags(prompt("tags (comma-separated, optional): "))
	source_url := prompt("source url (optional -- sends a webmention): ")
	entry_kind := ""
	if source_url != "" {
		entry_kind = pick_kind(suggest_kind(body))
	}

	id, err := next_note_id()
	if err != nil {
		return err
	}

	frontmatter := build_note_frontmatter(id, time.Now(), level, body, source_url, entry_kind, tags)
	note_path := filepath.Join(notes_content_dir, fmt.Sprintf("%d.md", id))
	if err := write_atomic(note_path, frontmatter+body+"\n"); err != nil {
		return fmt.Errorf("writing %s: %w", note_path, err)
	}

	if err := run_hugo_build(); err != nil {
		return err
	}

	send_webmention_or_warn(fmt.Sprintf("%s/notes/%d/", site_base_url, id), source_url)

	fmt.Printf("note published\n  id: %d\n  lvl: %s\n  permalink: /notes/%d/\n", id, level, id)
	if source_url != "" {
		fmt.Printf("  source: %s (%s)\n", source_url, entry_kind)
	}
	return nil
}

func run_post(draft_path string) error {
	absolute_draft_path, err := filepath.Abs(draft_path)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}
	if filepath.Dir(absolute_draft_path) != posts_dir {
		return fmt.Errorf("%s is not directly inside %s", absolute_draft_path, posts_dir)
	}
	if filepath.Ext(absolute_draft_path) != ".md" {
		return fmt.Errorf("%s is not a .md file", absolute_draft_path)
	}

	body, err := os.ReadFile(absolute_draft_path)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absolute_draft_path, err)
	}

	title := strings.TrimSuffix(filepath.Base(absolute_draft_path), ".md")
	slug := slugify(title)
	if slug == "" {
		return fmt.Errorf("title %q produces an empty slug", title)
	}

	published_path := filepath.Join(posts_dir, slug+".md")
	if published_path != absolute_draft_path && file_exists(published_path) {
		return fmt.Errorf("slug %q already exists at %s; rename the file or resolve the collision", slug, published_path)
	}

	summary := prompt("summary: ")
	tags := split_tags(prompt("tags (comma-separated): "))

	date := time.Now().Format(frontmatter_date_layout)
	frontmatter := build_frontmatter(title, slug, date, summary, tags)
	if err := write_atomic(published_path, frontmatter+string(body)); err != nil {
		return fmt.Errorf("writing %s: %w", published_path, err)
	}

	if err := remove_original_draft(absolute_draft_path, published_path); err != nil {
		return err
	}

	if err := run_hugo_build(); err != nil {
		return err
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, published_path, date)
	return nil
}

func remove_original_draft(draft_path, published_path string) error {
	if draft_path == published_path {
		return nil
	}
	if err := os.Remove(draft_path); err != nil {
		return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", published_path, draft_path, err)
	}
	return nil
}

func build_note_frontmatter(id int, published time.Time, level, body, source_url, entry_kind string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("---\n")
	fmt.Fprintf(&frontmatter, "id: %d\n", id)
	fmt.Fprintf(&frontmatter, "slug: %d\n", id)
	fmt.Fprintf(&frontmatter, "title: '%s'\n", yaml_single_quote_escape(derive_title(body)))
	fmt.Fprintf(&frontmatter, "date: '%s'\n", published.Format(frontmatter_date_layout))
	fmt.Fprintf(&frontmatter, "lvl: %s\n", level)
	frontmatter.WriteString("classification: NOTE\n")
	if source_url != "" {
		fmt.Fprintf(&frontmatter, "source_url: '%s'\n", yaml_single_quote_escape(source_url))
		fmt.Fprintf(&frontmatter, "entry_kind: %s\n", entry_kind)
	}
	write_tags(&frontmatter, tags)
	frontmatter.WriteString("---\n\n")
	return frontmatter.String()
}

func build_frontmatter(title, slug, date, summary string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("---\n")
	fmt.Fprintf(&frontmatter, "title: '%s'\n", yaml_single_quote_escape(title))
	fmt.Fprintf(&frontmatter, "date: '%s'\n", date)
	fmt.Fprintf(&frontmatter, "slug: %s\n", slug)
	fmt.Fprintf(&frontmatter, "summary: '%s'\n", yaml_single_quote_escape(summary))
	write_tags(&frontmatter, tags)
	frontmatter.WriteString("---\n\n")
	return frontmatter.String()
}

// two-space indent matches what prettier produces when content files are edited by hand
func write_tags(frontmatter *strings.Builder, tags []string) {
	frontmatter.WriteString("tags:\n")
	for _, tag := range tags {
		fmt.Fprintf(frontmatter, "  - %s\n", tag)
	}
}

func suggest_kind(body string) string {
	for _, line := range strings.Split(body, "\n") {
		if strings.HasPrefix(strings.TrimSpace(line), ">") {
			return "quote"
		}
	}
	return "reply"
}

func compose_in_editor(scratch_pattern string) (string, error) {
	scratch_file, err := os.CreateTemp("/tmp", scratch_pattern)
	if err != nil {
		return "", fmt.Errorf("creating scratch file: %w", err)
	}
	scratch_path := scratch_file.Name()
	defer os.Remove(scratch_path)
	scratch_file.Close()

	editor := os.Getenv("EDITOR")
	if editor == "" {
		editor = default_editor
	}

	command := exec.Command(editor, scratch_path)
	command.Stdin = os.Stdin
	command.Stdout = os.Stdout
	command.Stderr = os.Stderr
	if err := command.Run(); err != nil {
		return "", fmt.Errorf("running editor: %w", err)
	}

	content, err := os.ReadFile(scratch_path)
	if err != nil {
		return "", fmt.Errorf("reading scratch file: %w", err)
	}
	return string(content), nil
}

func pick_level() string {
	fmt.Println("lvl:")
	for index, level := range allowed_levels {
		fmt.Printf("  %d) %s\n", index+1, level)
	}

	choice := prompt("choice [default: note]: ")
	if choice == "" {
		return default_level
	}
	if number, err := strconv.Atoi(choice); err == nil && number >= 1 && number <= len(allowed_levels) {
		return allowed_levels[number-1]
	}
	if slices.Contains(allowed_levels, choice) {
		return choice
	}

	fmt.Println("not recognized, defaulting to note")
	return default_level
}

func pick_kind(default_kind string) string {
	fmt.Println("kind:")
	for index, kind := range allowed_kinds {
		fmt.Printf("  %d) %s\n", index+1, kind)
	}

	choice := prompt(fmt.Sprintf("choice [default: %s]: ", default_kind))
	if choice == "" {
		return default_kind
	}
	if number, err := strconv.Atoi(choice); err == nil && number >= 1 && number <= len(allowed_kinds) {
		return allowed_kinds[number-1]
	}
	if slices.Contains(allowed_kinds, choice) {
		return choice
	}

	fmt.Printf("not recognized, defaulting to %s\n", default_kind)
	return default_kind
}

func next_note_id() (int, error) {
	entries, err := os.ReadDir(notes_content_dir)
	if os.IsNotExist(err) {
		return 1, nil
	}
	if err != nil {
		return 0, fmt.Errorf("reading %s: %w", notes_content_dir, err)
	}

	highest_id := 0
	for _, entry := range entries {
		id, err := strconv.Atoi(strings.TrimSuffix(entry.Name(), ".md"))
		if entry.IsDir() || err != nil {
			continue
		}
		highest_id = max(highest_id, id)
	}
	return highest_id + 1, nil
}

func strip_blockquote_markers(text string) string {
	lines := strings.Split(text, "\n")
	cleaned_lines := make([]string, 0, len(lines))
	for _, line := range lines {
		cleaned_line := strings.TrimSpace(strings.TrimPrefix(strings.TrimSpace(line), ">"))
		cleaned_lines = append(cleaned_lines, cleaned_line)
	}
	return strings.Join(cleaned_lines, " ")
}

func derive_title(body string) string {
	const max_runes = 60

	collapsed_text := whitespace_run.ReplaceAllString(strings.TrimSpace(strip_blockquote_markers(body)), " ")
	runes := []rune(collapsed_text)
	if len(runes) <= max_runes {
		return collapsed_text
	}

	truncated := string(runes[:max_runes])
	if last_space := strings.LastIndex(truncated, " "); last_space > 0 {
		truncated = truncated[:last_space]
	}
	return truncated + "…"
}

func slugify(title string) string {
	lowercased := strings.ToLower(title)
	alphanumeric_only := non_alphanumeric_or_space.ReplaceAllString(lowercased, "")
	dashed := whitespace_run.ReplaceAllString(alphanumeric_only, "-")
	return strings.Trim(dash_run.ReplaceAllString(dashed, "-"), "-")
}

func run_hugo_build() error {
	command := exec.Command("hugo", "build")
	command.Dir = repo_root
	output, err := command.CombinedOutput()
	fmt.Print(string(output))
	if err != nil {
		return fmt.Errorf("hugo build failed: %w", err)
	}
	return nil
}

func send_webmention_or_warn(source_url, target_url string) {
	if target_url == "" {
		return
	}
	if err := send_webmention(source_url, target_url); err != nil {
		fmt.Fprintln(os.Stderr, "webmention warning:", err)
	}
}

func send_webmention(source_url, target_url string) error {
	endpoint, err := discover_webmention_endpoint(target_url)
	if err != nil {
		return err
	}

	response, err := http_client.PostForm(endpoint, url.Values{"source": {source_url}, "target": {target_url}})
	if err != nil {
		return fmt.Errorf("posting to %s: %w", endpoint, err)
	}
	defer response.Body.Close()

	if response.StatusCode >= 400 {
		return fmt.Errorf("webmention endpoint %s returned %d", endpoint, response.StatusCode)
	}
	return nil
}

func discover_webmention_endpoint(target_url string) (string, error) {
	response, err := http_client.Get(target_url)
	if err != nil {
		return "", fmt.Errorf("fetching target: %w", err)
	}
	defer response.Body.Close()

	link_headers := strings.Join(response.Header.Values("Link"), ", ")
	if match := webmention_link_header.FindStringSubmatch(link_headers); match != nil {
		return resolve_url(target_url, match[1])
	}

	body, err := io.ReadAll(io.LimitReader(response.Body, max_discovery_body_bytes))
	if err != nil {
		return "", fmt.Errorf("reading target body: %w", err)
	}

	match := webmention_link_tag.FindStringSubmatch(string(body))
	if match == nil {
		return "", fmt.Errorf("no webmention endpoint advertised by %s", target_url)
	}

	endpoint := match[1]
	if endpoint == "" {
		endpoint = match[2]
	}
	return resolve_url(target_url, endpoint)
}

func resolve_url(base_url, reference string) (string, error) {
	base, err := url.Parse(base_url)
	if err != nil {
		return "", err
	}
	resolved, err := base.Parse(reference)
	if err != nil {
		return "", err
	}
	return resolved.String(), nil
}

func yaml_single_quote_escape(value string) string {
	return strings.ReplaceAll(value, "'", "''")
}

func prompt(label string) string {
	fmt.Print(label)
	standard_input.Scan()
	return strings.TrimSpace(standard_input.Text())
}

func split_tags(raw_tags string) []string {
	tags := []string{}
	for _, part := range strings.Split(raw_tags, ",") {
		tag := strings.TrimSpace(part)
		if tag == "" {
			continue
		}
		tags = append(tags, tag)
	}
	return tags
}

func file_exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

func write_atomic(path, content string) error {
	temporary_path := path + ".tmp"
	if err := os.WriteFile(temporary_path, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(temporary_path, path)
}

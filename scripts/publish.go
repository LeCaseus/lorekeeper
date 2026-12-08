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
	default_note_emoji         = "📝"
	frontmatter_date_layout    = "2006-01-02T15:04:05-07:00"
	note_id_layout             = "20060102150405"
	note_day_layout            = "20060102"
	note_title_date_layout     = "02 January 2006"
	webmention_user_agent      = "lorementions/1.0"
	webmention_request_timeout = 15 * time.Second
	max_discovery_body_bytes   = 1 << 20
)

// each level needs a matching .entry-row .lvl[data-lvl="..."] rule in styles.css
var allowed_levels = []string{"info", "warn", "note"}

// each kind needs a matching entry under params.note_kinds in hugo.toml and in kind_emojis
var allowed_kinds = []string{"reply", "like", "bookmark", "quote"}

var kind_emojis = map[string]string{
	"reply":    "↩️",
	"like":     "❤️",
	"bookmark": "🔖",
	"quote":    "💬",
}

var err_usage = errors.New("usage")

var (
	non_alphanumeric_or_space = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace_run            = regexp.MustCompile(`\s+`)
	dash_run                  = regexp.MustCompile(`-+`)
	webmention_link_header    = regexp.MustCompile(`<([^>]+)>;\s*rel="?webmention"?`)
	html_link_or_anchor       = regexp.MustCompile(`(?i)<(?:link|a)\s[^>]*>`)
	rel_attribute             = regexp.MustCompile(`(?i)\srel=["']([^"']*)["']`)
	href_attribute            = regexp.MustCompile(`(?i)\shref=["']([^"']*)["']`)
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

	published := time.Now()
	id, err := new_note_id(published)
	if err != nil {
		return err
	}
	title, err := build_note_title(published, entry_kind)
	if err != nil {
		return err
	}

	frontmatter := build_note_frontmatter(id, published, title, level, source_url, entry_kind, tags)
	note_path := filepath.Join(notes_content_dir, fmt.Sprintf("%d.md", id))
	if err := write_atomic(note_path, frontmatter+body+"\n"); err != nil {
		return fmt.Errorf("writing %s: %w", note_path, err)
	}

	if err := run_hugo_build(); err != nil {
		return err
	}

	send_webmention_or_warn(fmt.Sprintf("%s/notes/%d/", site_base_url, id), source_url)

	fmt.Printf("note published\n  id: %d\n  title: %s\n  lvl: %s\n  permalink: /notes/%d/\n", id, title, level, id)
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

func build_note_frontmatter(id int, published time.Time, title, level, source_url, entry_kind string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("+++\n")
	fmt.Fprintf(&frontmatter, "id = %d\n", id)
	fmt.Fprintf(&frontmatter, "slug = %d\n", id)
	fmt.Fprintf(&frontmatter, "title = %s\n", strconv.Quote(title))
	fmt.Fprintf(&frontmatter, "date = %s\n", published.Format(frontmatter_date_layout))
	fmt.Fprintf(&frontmatter, "lvl = %s\n", strconv.Quote(level))
	frontmatter.WriteString("classification = \"NOTE\"\n")
	if source_url != "" {
		fmt.Fprintf(&frontmatter, "source_url = %s\n", strconv.Quote(source_url))
		fmt.Fprintf(&frontmatter, "entry_kind = %s\n", strconv.Quote(entry_kind))
	}
	write_tags(&frontmatter, tags)
	frontmatter.WriteString("+++\n\n")
	return frontmatter.String()
}

func build_frontmatter(title, slug, date, summary string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("+++\n")
	fmt.Fprintf(&frontmatter, "title = %s\n", strconv.Quote(title))
	fmt.Fprintf(&frontmatter, "date = %s\n", date)
	fmt.Fprintf(&frontmatter, "slug = %s\n", strconv.Quote(slug))
	fmt.Fprintf(&frontmatter, "summary = %s\n", strconv.Quote(summary))
	write_tags(&frontmatter, tags)
	frontmatter.WriteString("+++\n\n")
	return frontmatter.String()
}

func write_tags(frontmatter *strings.Builder, tags []string) {
	quoted_tags := make([]string, len(tags))
	for index, tag := range tags {
		quoted_tags[index] = strconv.Quote(tag)
	}
	fmt.Fprintf(frontmatter, "tags = [%s]\n", strings.Join(quoted_tags, ", "))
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

func new_note_id(published time.Time) (int, error) {
	id, err := strconv.Atoi(published.Format(note_id_layout))
	if err != nil {
		return 0, fmt.Errorf("building note id: %w", err)
	}
	for file_exists(filepath.Join(notes_content_dir, fmt.Sprintf("%d.md", id))) {
		id++
	}
	return id, nil
}

func count_notes_on_day(published time.Time) (int, error) {
	entries, err := os.ReadDir(notes_content_dir)
	if os.IsNotExist(err) {
		return 0, nil
	}
	if err != nil {
		return 0, fmt.Errorf("reading %s: %w", notes_content_dir, err)
	}

	day_prefix := published.Format(note_day_layout)
	notes_on_day := 0
	for _, entry := range entries {
		if strings.HasPrefix(entry.Name(), day_prefix) && strings.HasSuffix(entry.Name(), ".md") {
			notes_on_day++
		}
	}
	return notes_on_day, nil
}

func build_note_title(published time.Time, entry_kind string) (string, error) {
	notes_on_day, err := count_notes_on_day(published)
	if err != nil {
		return "", err
	}

	emoji := default_note_emoji
	if kind_emoji, found := kind_emojis[entry_kind]; found {
		emoji = kind_emoji
	}
	return fmt.Sprintf("%s %s // Entry %02d", emoji, published.Format(note_title_date_layout), notes_on_day+1), nil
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
	fmt.Printf("  webmention sent to %s (%d)\n", endpoint, response.StatusCode)
	return nil
}

func discover_webmention_endpoint(target_url string) (string, error) {
	request, err := http.NewRequest(http.MethodGet, target_url, nil)
	if err != nil {
		return "", fmt.Errorf("building request: %w", err)
	}
	request.Header.Set("User-Agent", webmention_user_agent)

	response, err := http_client.Do(request)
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

	endpoint, found := find_endpoint_in_html(string(body))
	if !found {
		return "", fmt.Errorf("no webmention endpoint advertised by %s", target_url)
	}

	return resolve_url(target_url, endpoint)
}

func find_endpoint_in_html(body string) (string, bool) {
	for _, tag := range html_link_or_anchor.FindAllString(body, -1) {
		rel := rel_attribute.FindStringSubmatch(tag)
		if rel == nil || !slices.Contains(strings.Fields(strings.ToLower(rel[1])), "webmention") {
			continue
		}
		if href := href_attribute.FindStringSubmatch(tag); href != nil {
			return href[1], true
		}
	}
	return "", false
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

package main

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

const postsDir = "/home/lecaseus/selfhosted/www/content/posts"

var (
	nonAlnumSpace = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace    = regexp.MustCompile(`\s+`)
	extraDashes   = regexp.MustCompile(`-+`)
	singleQuote   = regexp.MustCompile(`'`)
)

func main() {
	if len(os.Args) != 3 || os.Args[1] != "publish" {
		fmt.Fprintln(os.Stderr, "usage: publish publish <path-to-md-file-in-posts-dir>")
		os.Exit(1)
	}

	if err := run(os.Args[2]); err != nil {
		fmt.Fprintln(os.Stderr, "error:", err)
		os.Exit(1)
	}
}

func run(inputPath string) error {
	absPath, err := filepath.Abs(inputPath)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}

	if filepath.Dir(absPath) != postsDir {
		return fmt.Errorf("%s is not directly inside %s", absPath, postsDir)
	}

	if filepath.Ext(absPath) != ".md" {
		return fmt.Errorf("%s is not a .md file", absPath)
	}

	if _, err := os.Stat(absPath); err != nil {
		return fmt.Errorf("file not found: %w", err)
	}

	title := strings.TrimSuffix(filepath.Base(absPath), ".md")
	slug := slugify(title)
	newPath := filepath.Join(postsDir, slug+".md")

	if newPath != absPath {
		if _, err := os.Stat(newPath); err == nil {
			return fmt.Errorf("slug %q already exists at %s — rename the file or resolve the collision", slug, newPath)
		}
	}

	summary := prompt("summary: ")
	tags := splitTags(prompt("tags (comma-separated): "))

	body, err := os.ReadFile(absPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absPath, err)
	}

	date := time.Now().Format("2006-01-02T15:04:05-07:00")
	frontmatter := buildFrontmatter(title, slug, date, summary, tags)
	content := frontmatter + string(body)

	if err := writeAtomic(newPath, content); err != nil {
		return fmt.Errorf("writing %s: %w", newPath, err)
	}

	if newPath != absPath {
		if err := os.Remove(absPath); err != nil {
			return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", newPath, absPath, err)
		}
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, newPath, date)
	return nil
}

func slugify(title string) string {
	lower := strings.ToLower(title)
	stripped := nonAlnumSpace.ReplaceAllString(lower, "")
	dashed := whitespace.ReplaceAllString(stripped, "-")
	collapsed := extraDashes.ReplaceAllString(dashed, "-")
	return strings.Trim(collapsed, "-")
}

func buildFrontmatter(title, slug, date, summary string, tags []string) string {
	var b strings.Builder
	b.WriteString("---\n")
	fmt.Fprintf(&b, "title: %s\n", title)
	fmt.Fprintf(&b, "date: '%s'\n", date)
	fmt.Fprintf(&b, "slug: %s\n", slug)
	fmt.Fprintf(&b, "summary: '%s'\n", yamlSingleQuoteEscape(summary))
	b.WriteString("tags:\n")
	for _, tag := range tags {
		fmt.Fprintf(&b, "- %s\n", tag)
	}
	b.WriteString("---\n\n")
	return b.String()
}

func yamlSingleQuoteEscape(value string) string {
	return singleQuote.ReplaceAllString(value, "''")
}

func prompt(label string) string {
	fmt.Print(label)
	scanner := bufio.NewScanner(os.Stdin)
	scanner.Scan()
	return strings.TrimSpace(scanner.Text())
}

func splitTags(raw string) []string {
	if raw == "" {
		return []string{}
	}
	parts := strings.Split(raw, ",")
	tags := make([]string, 0, len(parts))
	for _, p := range parts {
		trimmed := strings.TrimSpace(p)
		if trimmed != "" {
			tags = append(tags, trimmed)
		}
	}
	return tags
}

func writeAtomic(path, content string) error {
	tmpPath := path + ".tmp"
	if err := os.WriteFile(tmpPath, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(tmpPath, path)
}
